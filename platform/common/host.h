#pragma once
void host_set_disc_root(const char* r);
void host_fatal_exit(void);
void host_load_settings(const char* path);
void host_open_log(const char* path);   /* лог в файл вместо stdout */
