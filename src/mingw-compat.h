// SPDX-License-Identifier: LGPL-2.1-or-later
// Copyright (C) 2026 Dénes Tornyi
//
// Included before all of WinBtrfs' sources (see the Makefile). Provides things that are missing from older
// versions of MinGW-w64 and GCC.

#pragma once

#ifndef FILE_DISPOSITION_DELETE
#define FILE_DISPOSITION_DELETE                     0x00000001
#define FILE_DISPOSITION_POSIX_SEMANTICS            0x00000002
#define FILE_DISPOSITION_FORCE_IMAGE_SECTION_CHECK  0x00000004
#define FILE_DISPOSITION_IGNORE_READONLY_ATTRIBUTE  0x00000010
#endif

// The driver is compiled with Clang (see cmake/clang-mingw64.cmake). Its MinGW target has no __cpuidex, and doesn't
// inline functions from headers inside a __try, so each file gets its own copy.
#if defined(__clang__) && !defined(__cplusplus) && !defined(__ASSEMBLER__)
#define FORCEINLINE static __inline__
static __inline__ void volume_drivers_cpuidex(int regs[4], int leaf, int subleaf) {
    __asm__ __volatile__("cpuid" : "=a"(regs[0]), "=b"(regs[1]), "=c"(regs[2]), "=d"(regs[3]) : "0"(leaf), "2"(subleaf));
}
#define __cpuidex volume_drivers_cpuidex
#endif

// std::out_ptr from C++23, for std::unique_ptr only. libstdc++ has this since GCC 14. CMake also runs test
// compiles without -std, hence the check.
#if defined(__cplusplus) && __cplusplus >= 202002L
#include <memory>
#include <version>

#ifndef __cpp_lib_out_ptr
namespace std {
template<class T, class D>
class unique_out_ptr {
    using pointer = typename unique_ptr<T, D>::pointer;
    unique_ptr<T, D>& owner;
    pointer p = {};

public:
    explicit unique_out_ptr(unique_ptr<T, D>& o) : owner(o) { owner.reset(); }
    unique_out_ptr(const unique_out_ptr&) = delete;
    ~unique_out_ptr() {
        if (p)
            owner.reset(p);
    }
    operator pointer*() { return &p; }
    operator void**() requires(!is_same_v<pointer, void*>) { return reinterpret_cast<void**>(&p); }
};

template<class T, class D>
unique_out_ptr<T, D> out_ptr(unique_ptr<T, D>& o) {
    return unique_out_ptr<T, D>(o);
}
}
#endif
#endif
