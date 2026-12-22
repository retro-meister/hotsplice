#pragma once

// What the test's shared library offers the program.

#if defined(_WIN32)
#if defined(SHLIB_BUILD)
#define SHLIB_API __declspec(dllexport)
#else
#define SHLIB_API __declspec(dllimport)
#endif
#else
#define SHLIB_API __attribute__((visibility("default")))
#endif

SHLIB_API int shlib_value();
SHLIB_API int shlib_calls();
SHLIB_API int shlib_inner_seen();
SHLIB_API int shlib_thread_local();
SHLIB_API extern int shlib_state;
