/* Ядро растеризации: треугольник строками y0..y1, пиксели обрабатываются пачками по BN.
 * Подключается из gx_raster.c один или два раза (базовый набор команд и AVX2) с разными K() и KATTR.
 * Циклы по i нарочно простые: их векторизует компилятор. Арифметика float идёт в том же порядке,
 * что и в попиксельном варианте, поэтому результат от набора команд не зависит. */

KATTR static void K(shade)(const RState* R, const Tri* T, Batch* B) {
	const ScrVtx *v0 = &s_vtx[T->v0], *v1 = &s_vtx[T->v1], *v2 = &s_vtx[T->v2];
	const int cnt = B->n, m = (cnt + 7) & ~7;
	for (int i = cnt; i < m; i++) { B->w0[i] = B->w0[0]; B->w1[i] = B->w1[0]; B->w2[i] = B->w2[0]; }
	const float *w0 = B->w0, *w1 = B->w1, *w2 = B->w2;
	ALN float rw[BN], cs[8][BN], ct[8][BN];
	ALN int col[2][4][BN], v[V_N][BN];

	for (int i = 0; i < m; i++) rw[i] = 1.f / (w0[i] * v0->iw + w1[i] * v1->iw + w2[i] * v2->iw);
	for (int ch = 0; ch < 2; ch++) for (int k = 0; k < 4; k++) {
		int* o = col[ch][k];
		if (ch >= R->nch) { for (int i = 0; i < m; i++) o[i] = 0; continue; }
		float a0 = v0->a[ch * 4 + k], a1 = v1->a[ch * 4 + k], a2 = v2->a[ch * 4 + k];
		for (int i = 0; i < m; i++) {
			float f = (w0[i] * a0 + w1[i] * a1 + w2[i] * a2) * rw[i];
			f = f < 0 ? 0 : f; f = f > 255 ? 255 : f;
			o[i] = (int)f;
		}
	}
	for (int t = 0; t < 8; t++) {
		if (t >= R->ntc) { for (int i = 0; i < m; i++) cs[t][i] = ct[t][i] = 0; continue; }
		const float *a = &v0->a[8 + t * 3], *b = &v1->a[8 + t * 3], *c = &v2->a[8 + t * 3];
		for (int i = 0; i < m; i++) {
			float s = (w0[i] * a[0] + w1[i] * b[0] + w2[i] * c[0]) * rw[i];
			float u = (w0[i] * a[1] + w1[i] * b[1] + w2[i] * c[1]) * rw[i];
			float q = (w0[i] * a[2] + w1[i] * b[2] + w2[i] * c[2]) * rw[i];
			q = q == 0.f ? 1.f : q;
			cs[t][i] = s / q; ct[t][i] = u / q;
		}
	}

	/* ---- TEV */
	for (int k = 0; k < 16; k++) for (int i = 0; i < m; i++) v[k][i] = R->reg[k];
	for (int i = 0; i < m; i++) { v[V_255][i] = 255; v[V_128][i] = 128; v[V_0][i] = 0; }
	for (int s = 0; s < R->nst; s++) {
		const Stage* t = &R->st[s];
		const uint32_t cenv = t->cenv, aenv = t->aenv;
		if (t->px) {
			ALN int xi[BN], yi[BN]; ALN uint32_t px[BN];
			const float *ps = cs[t->coord], *pt = ct[t->coord], fw = t->ks, fh = t->kt;
			for (int i = 0; i < m; i++) { xi[i] = ifloor(ps[i] * fw); yi[i] = ifloor(pt[i] * fh); }
			K(wrap)(xi, m, t->w, t->wm_s); K(wrap)(yi, m, t->h, t->wm_t);
			for (int i = 0; i < m; i++) px[i] = t->px[yi[i] * t->w + xi[i]];
			for (int c = 0; c < 4; c++) { int sh = 8 * t->tsw[c]; for (int i = 0; i < m; i++) v[V_TEX + c][i] = (px[i] >> sh) & 255; }
		} else for (int c = 0; c < 4; c++) for (int i = 0; i < m; i++) v[V_TEX + c][i] = 255;
		for (int c = 0; c < 4; c++) {
			const int* q = t->chan < 2 ? col[t->chan][t->rsw[c]] : v[V_0];
			for (int i = 0; i < m; i++) v[V_RAS + c][i] = q[i];
			for (int i = 0; i < m; i++) v[V_K + c][i] = t->k[c];
		}
		ALN int res[4][BN];
		for (int c = 0; c < 4; c++) {
			const uint32_t env = c < 3 ? cenv : aenv;
			const int *a, *b, *cc, *d;
			if (c < 3) { a = v[t->ci[0][c]]; b = v[t->ci[1][c]]; cc = v[t->ci[2][c]]; d = v[t->ci[3][c]]; }
			else { a = v[t->ai[0]]; b = v[t->ai[1]]; cc = v[t->ai[2]]; d = v[t->ai[3]]; }
			const int bias = (env >> 16) & 3, op = (env >> 18) & 1, sc = (env >> 20) & 3;
			int* o = res[c];
			if (bias == 3) {              /* режим сравнения: d + (a cmp b ? c : 0) */
				if (sc == 3) {            /* по своему каналу */
					for (int i = 0; i < m; i++) o[i] = d[i] + ((op ? a[i] == b[i] : a[i] > b[i]) ? cc[i] : 0);
				} else {                  /* R8 / GR16 / BGR24 — по каналам цвета (и для альфы) */
					const int *ar = v[t->ci[0][0]], *ag = v[t->ci[0][1]], *ab = v[t->ci[0][2]];
					const int *br = v[t->ci[1][0]], *bg = v[t->ci[1][1]], *bb = v[t->ci[1][2]];
					const int mg = sc >= 1 ? -1 : 0, mb = sc >= 2 ? -1 : 0;
					for (int i = 0; i < m; i++) {
						int x = ((ab[i] << 16) & mb) | ((ag[i] << 8) & mg) | ar[i], y = ((bb[i] << 16) & mb) | ((bg[i] << 8) & mg) | br[i];
						o[i] = d[i] + ((op ? x == y : x > y) ? cc[i] : 0);
					}
				}
			} else {
				const int bv = bias == 1 ? 128 : bias == 2 ? -128 : 0, sl = sc == 1 ? 1 : sc == 2 ? 2 : 0, sr = sc == 3;
				for (int i = 0; i < m; i++) {
					int e = cc[i] & 255; e += e >> 7;
					int l = ((a[i] & 255) * (256 - e) + (b[i] & 255) * e) >> 8;
					o[i] = (((d[i] + ((l ^ -op) + op) + bv) << sl) >> sr);
				}
			}
		}
		for (int c = 0; c < 4; c++) {
			const uint32_t env = c < 3 ? cenv : aenv;
			const int cl = (env >> 19) & 1, lo = cl ? 0 : -1024, hi = cl ? 255 : 1023;
			int* o = v[((env >> 22) & 3) * 4 + c]; const int* r = res[c];
			for (int i = 0; i < m; i++) { int x = r[i] < lo ? lo : r[i]; o[i] = x > hi ? hi : x; }
		}
	}

	/* ---- альфа-тест, смешивание, запись */
	ALN int src[4][BN], dst[4][BN], out[4][BN]; ALN uint32_t old[BN];
	for (int c = 0; c < 4; c++) for (int i = 0; i < m; i++) { int x = v[c][i] < 0 ? 0 : v[c][i]; src[c][i] = x > 255 ? 255 : x; }
	uint8_t pass[BN];
	if ((R->afn & 0xFF0000) == 0x3F0000 && ((R->afn >> 22) & 3) < 2) memset(pass, 1, sizeof pass);
	else for (int i = 0; i < cnt; i++) pass[i] = (uint8_t)alpha_test(R->afn, src[3][i]);
	const uint32_t bm = R->bm;
	for (int i = 0; i < cnt; i++) old[i] = s_efb[B->idx[i]];
	for (int i = cnt; i < m; i++) old[i] = 0;
	if (bm & 1) {
		for (int c = 0; c < 3; c++) for (int i = 0; i < m; i++) dst[c][i] = (old[i] >> (8 * c)) & 255;
		for (int i = 0; i < m; i++) dst[3][i] = R->has_alpha ? (int)(old[i] >> 24) : 255;
		for (int c = 0; c < 4; c++) {
			if (bm & 0x800) { for (int i = 0; i < m; i++) { int x = dst[c][i] - src[c][i]; out[c][i] = x < 0 ? 0 : x; } continue; }
			ALN int fs[BN], fd[BN];
			K(factor)((bm >> 8) & 7, 1, src, dst, c, m, fs); K(factor)((bm >> 5) & 7, 0, src, dst, c, m, fd);
			for (int i = 0; i < m; i++) { int x = (src[c][i] * fs[i] + dst[c][i] * fd[i]) / 255; out[c][i] = x > 255 ? 255 : x; }
		}
	} else memcpy(out, src, sizeof out);
	if (R->dsta & 0x100) for (int i = 0; i < m; i++) out[3][i] = R->dsta & 255;
	uint32_t mask = (bm & 8 ? 0x00FFFFFFu : 0) | ((bm & 0x10) && R->has_alpha ? 0xFF000000u : 0);
	for (int i = 0; i < m; i++) old[i] = (old[i] & ~mask) | (((uint32_t)out[0][i] | (uint32_t)out[1][i] << 8 | (uint32_t)out[2][i] << 16 | (uint32_t)out[3][i] << 24) & mask);
	const int zw = (R->zm & 0x11) == 0x11;
	for (int i = 0; i < cnt; i++) if (pass[i]) { s_efb[B->idx[i]] = old[i]; if (zw) s_zb[B->idx[i]] = B->z[i]; }
	B->n = 0;
}

KATTR static void K(raster_tri)(const Tri* T, int y0, int y1) {
	const ScrVtx *v0 = &s_vtx[T->v0], *v1 = &s_vtx[T->v1], *v2 = &s_vtx[T->v2];
	const RState* R = &s_st[T->st];
	const float inv = T->inv;
	const int x0 = T->x0, x1 = T->x1, ztest = R->zm & 1, zfn = ztest ? (R->zm >> 1) & 7 : 7;
	const int zlt = -(zfn & 1), zeq = -((zfn >> 1) & 1), zgt = -((zfn >> 2) & 1);
	Batch B; B.n = 0;
	/* w0, w1 и w2 линейны по x: заранее отбрасываем части строки, где они заведомо меньше порога.
	 * Запас eps покрывает погрешность float, точная проверка остаётся в цикле. */
	double di = inv, mx = 0, my = 0;
	const ScrVtx* vq[3] = { v0, v1, v2 };
	for (int k = 0; k < 3; k++) { double ax = fabs(vq[k]->x), ay = fabs(vq[k]->y); if (ax > mx) mx = ax; if (ay > my) my = ay; }
	double eps = 2.1e-5 + 2e-6 * (mx + s_ew) * (my + s_eh) * fabs(di);
	double dx0 = ((double)v1->y - v2->y) * di, dx1 = ((double)v2->y - v0->y) * di, dw[3] = { dx0, dx1, -dx0 - dx1 };
	double rdw[3]; for (int k = 0; k < 3; k++) rdw[k] = fabs(dw[k]) > 1e-9 ? 1.0 / dw[k] : 0;
	for (int y = y0; y <= y1; y++) {
		const float py = y + 0.5f;
		double pyd = py, c0 = ((double)v1->x * (v2->y - pyd) - (double)v2->x * (v1->y - pyd)) * di;
		double c1 = ((double)v2->x * (v0->y - pyd) - (double)v0->x * (v2->y - pyd)) * di, cw[3] = { c0, c1, 1 - c0 - c1 };
		double lo = x0, hi = x1;
		for (int k = 0; k < 3; k++) {     /* cw + dw * (x + 0.5) >= -eps */
			if (rdw[k] > 0) { double b = (-eps - cw[k]) * rdw[k] - 1.5; if (b > lo) lo = b; }
			else if (rdw[k] < 0) { double b = (-eps - cw[k]) * rdw[k] + 0.5; if (b < hi) hi = b; }
		}
		if (!(lo <= hi)) continue;
		const int xa = (int)lo, xb = (int)hi;
		const float e1 = v2->y - py, e2 = v1->y - py, e3 = v0->y - py;
		for (int x = xa; x <= xb; x += BN) {
			const int row = y * s_ew + x, len = xb - x + 1 < BN ? xb - x + 1 : BN, m = (len + 7) & ~7;
			ALN float w0[BN], w1[BN], w2[BN]; ALN int zi[BN], ok[BN];
			for (int i = 0; i < m; i++) {
				float px = (float)(x + i) + 0.5f;
				w0[i] = ((v1->x - px) * e1 - (v2->x - px) * e2) * inv;
				w1[i] = ((v2->x - px) * e3 - (v0->x - px) * e1) * inv;
				w2[i] = 1.f - w0[i] - w1[i];
				float z = w0[i] * v0->z + w1[i] * v1->z + w2[i] * v2->z;
				int q = (int)z; q = q < 0 ? 0 : q; zi[i] = q > 0xFFFFFF ? 0xFFFFFF : q;
				ok[i] = -(int)(!(w0[i] < -1e-5f) & !(w1[i] < -1e-5f) & !(w2[i] < -1e-5f));
			}
			if (zfn != 7) {
				ALN int zd[BN]; memset(zd, 0, sizeof zd); memcpy(zd, &s_zb[row], sizeof(int) * len);
				for (int i = 0; i < m; i++) ok[i] &= (-(zi[i] < zd[i]) & zlt) | (-(zi[i] == zd[i]) & zeq) | (-(zi[i] > zd[i]) & zgt);
			}
			for (int i = 0; i < len; i++) {
				if (!ok[i]) continue;
				int n = B.n++;
				B.w0[n] = w0[i]; B.w1[n] = w1[i]; B.w2[n] = w2[i]; B.z[n] = (uint32_t)zi[i]; B.idx[n] = row + i;
				if (B.n == BN) K(shade)(R, T, &B);
			}
		}
	}
	if (B.n) K(shade)(R, T, &B);
}
