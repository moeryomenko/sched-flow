#pragma once

#include <features.h>
#include <version>

#if !defined(__linux__) || !defined(__x86_64__) || !defined(__LP64__) ||       \
    !defined(__GLIBC__) || __GLIBC__ != 2 || __GLIBC_MINOR__ != 44 ||          \
    !defined(__GLIBCXX__) || __GLIBCXX__ != 20260810
#error The signal-safe start audit requires the selected Linux x86-64 ABI
#endif
