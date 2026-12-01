#pragma once
#include "ffconf.h"

#if FF_USE_LFN == 0
#error "exFAT needs FatFs long file names enabled"
#endif
#undef FF_FS_EXFAT
#define FF_FS_EXFAT 1

// FatFs also tests this setting in a C expression on the exFAT path.
#ifndef CONFIG_FATFS_USE_LABEL
#undef FF_USE_LABEL
#define FF_USE_LABEL 0
#endif
