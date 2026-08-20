#ifndef HSFUSER_NEWER_ABI_H
#define HSFUSER_NEWER_ABI_H

/* The definitions below are the small userspace preamble needed to consume
 * the unchanged GPL-visible hsfmodem API headers. */
#ifndef __shimcall__
#define __shimcall__
#endif
#ifndef __stdcall
#define __stdcall
#endif

typedef void *PVOID;
typedef void *HANDLE;
typedef unsigned char BYTE;
typedef unsigned char UINT8;
typedef unsigned short UINT16;
typedef unsigned int UINT32;
typedef int BOOL;

#include "comtypes.h"
#include "comctrl_ex.h"

#endif
