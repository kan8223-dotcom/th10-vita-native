#pragma once
// newlib exposes the historical BSD `quad` macro. Game renderers use `quad`
// as an ordinary member name; include its defining header once, then retire
// the macro before parsing any game or third-party declarations.
#include <sys/types.h>
#ifdef quad
#undef quad
#endif
#if defined(__PSP__) || defined(__mips__) || defined(__powerpc__)
#error "Native Vita builds require the ARM main CPU"
#endif
