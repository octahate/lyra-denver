#pragma once

#ifdef __cplusplus
extern "C" {
#endif

int denver_runtime_run(void (*application)(void));
void denver_runtime_cleanup(void);
void denver_lvgl_assert(const char *file, unsigned line) __attribute__((noreturn));
void denver_lvgl_assert_info(const char **file, unsigned *line);
const char *denver_sd_path(const char *path);

#ifdef __cplusplus
}
#endif
