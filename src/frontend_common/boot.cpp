// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstdio>

#ifndef _WIN32
#include <sys/resource.h>
#endif

#include "frontend_common/boot.h"

namespace FrontendCommon {

void RaiseOpenFileLimit() {
#ifdef _WIN32
    // MSVCRT limits this to 2048 for some inexplicable (and likely arcane) reason,
    // so we have to account for that as well.
#ifdef __MSVCRT__
    _setmaxstdio(2048);
#else
    _setmaxstdio(8192);
#endif // __MSVCRT__
#else
    // Most sane systems should not hit the hard limit here.
    if (rlimit limit; getrlimit(RLIMIT_NOFILE, &limit) == 0) {
        limit.rlim_cur = std::min<rlim_t>(1048576, limit.rlim_max);
        setrlimit(RLIMIT_NOFILE, &limit);
    }
#endif // _WIN32
}

} // namespace FrontendCommon
