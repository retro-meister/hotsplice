#pragma once

// What the shared library's own files share. None of it is exported.

#if defined(_WIN32)
#define SHLIB_LOCAL
#else
#define SHLIB_LOCAL __attribute__((visibility("hidden")))
#endif

SHLIB_LOCAL int shlib_inner();
SHLIB_LOCAL extern int shlib_inner_count;
SHLIB_LOCAL extern const int shlib_table[3];

// The program has a function with this name too, which returns 1. Each side must keep reaching its own.
SHLIB_LOCAL int same_name();
