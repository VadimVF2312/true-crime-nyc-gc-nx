/* Звук на ПК: waveOut (winmm), 48 кГц, стерео, 16 бит. Отдельный поток берёт сэмплы из
 * кольца рантайма (rt_audio_pull) и держит в очереди NBUF буферов по BUF_FRAMES кадров.
 * TC_NOAUDIO=1 — не открывать устройство. Без windows.h — пустые заглушки. */
#include "runtime.h"
#include <stdlib.h>

#if defined(__has_include)
#  if __has_include(<windows.h>)
#    define HAVE_WIN32 1
#  endif
#endif

#ifdef HAVE_WIN32
#include <windows.h>
#include <mmsystem.h>

#define NBUF       4
#define BUF_FRAMES 1024                  /* ≈21 мс */

static HWAVEOUT s_wo;
static HANDLE   s_ev;
static WAVEHDR  s_hdr[NBUF];
static int16_t  s_buf[NBUF][BUF_FRAMES * 2];

static DWORD WINAPI audio_thread(LPVOID arg) {
	(void)arg;
	for (int i = 0; i < NBUF; i++) {
		s_hdr[i].lpData = (LPSTR)s_buf[i];
		s_hdr[i].dwBufferLength = sizeof s_buf[i];
		waveOutPrepareHeader(s_wo, &s_hdr[i], sizeof s_hdr[i]);
		rt_audio_pull(s_buf[i], BUF_FRAMES);
		waveOutWrite(s_wo, &s_hdr[i], sizeof s_hdr[i]);
	}
	for (;;) {
		WaitForSingleObject(s_ev, 50);
		for (int i = 0; i < NBUF; i++) {
			if (!(s_hdr[i].dwFlags & WHDR_DONE)) continue;
			rt_audio_pull(s_buf[i], BUF_FRAMES);
			waveOutWrite(s_wo, &s_hdr[i], sizeof s_hdr[i]);
		}
	}
	return 0;
}

void pc_audio_start(void) {
	const char* e = getenv("TC_NOAUDIO");
	if (e && *e && *e != '0') return;
	WAVEFORMATEX wf = {0};
	wf.wFormatTag = WAVE_FORMAT_PCM;
	wf.nChannels = 2;
	wf.nSamplesPerSec = 48000;
	wf.wBitsPerSample = 16;
	wf.nBlockAlign = 4;
	wf.nAvgBytesPerSec = 48000 * 4;
	s_ev = CreateEventA(NULL, FALSE, FALSE, NULL);
	if (waveOutOpen(&s_wo, WAVE_MAPPER, &wf, (DWORD_PTR)s_ev, 0, CALLBACK_EVENT) != MMSYSERR_NOERROR) {
		rt_log("audio: waveOutOpen не удался — звук выключен");
		return;
	}
	CreateThread(NULL, 0, audio_thread, NULL, 0, NULL);
	rt_log("audio: waveOut 48 кГц стерео");
}
#else
void pc_audio_start(void) {}
#endif
