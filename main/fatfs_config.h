#pragma once
#include "ffconf.h"

#if FF_USE_LFN == 0
#error "exFAT needs FatFs long file names enabled"
#endif
#undef FF_FS_EXFAT
#define FF_FS_EXFAT 1

// UTF-8 may use three bytes per UTF-16 code unit of a long filename.
#if FF_LFN_UNICODE == 2
#undef FF_LFN_BUF
#define FF_LFN_BUF (3 * FF_MAX_LFN)
#endif

// FatFs also tests this setting in a C expression on the exFAT path.
#ifndef CONFIG_FATFS_USE_LABEL
#undef FF_USE_LABEL
#define FF_USE_LABEL 0
#endif
