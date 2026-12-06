#ifndef HSFUSER_NEWER_ABI_H
#define HSFUSER_NEWER_ABI_H

/* Select the vendor object's symbol namespace through the Makefile. */
#ifndef HSF_SYM_PREFIX
#error "define HSF_SYM_PREFIX for the selected hsfmodem engine"
#endif
#define HSF_JOIN_SYMBOL(prefix, name) prefix##name
#define HSF_EXPAND_SYMBOL(prefix, name) HSF_JOIN_SYMBOL(prefix, name)
#define HSF_ENGINE_SYMBOL(name) HSF_EXPAND_SYMBOL(HSF_SYM_PREFIX, name)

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
