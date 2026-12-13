/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include "waka/host.h"
#include <exception>
#include <cstdio>
namespace waka {
inline int diagnostic(WakaDiagnostic* d, int status, const char* message) noexcept
{
    if (d) { d->status = status; std::snprintf(d->message, sizeof(d->message), "%s", message); }
    return status;
}
template<class F> int guard(WakaDiagnostic* d, F&& f) noexcept
{
    try { return f(); }
    catch (const std::exception& e) { return diagnostic(d, 3, e.what()); }
    catch (...) { return diagnostic(d, 3, "Unknown host exception"); }
}
}
