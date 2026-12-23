/* FatFs's own ff.h, without the <windows.h> it takes its integer types from
 * on Windows (which clashes with the DOS kernel's) */
#ifdef _WIN32
#undef _WIN32
#include_next "ff.h"
#define _WIN32 1
#else
#include_next "ff.h"
#endif
