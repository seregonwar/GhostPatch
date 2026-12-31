#ifndef CR_LOG_H
#define CR_LOG_H

#include <stddef.h>

#define CR_DATA_DIR        "/data/GhostPatch"
#define CR_LEGACY_DATA_DIR "/data/CheatRunner-ng"
#define CR_LOG_PATH        CR_DATA_DIR "/ghostpatch.log"
#define CR_PATCH_ROOT      CR_DATA_DIR "/patches"

void cr_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void cr_log_tail(char *out, size_t cap);
void cr_log_rotate(void);
void cr_mkdirs(const char *path);

#endif
