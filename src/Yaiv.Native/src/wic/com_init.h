// SPDX-License-Identifier: GPL-3.0-or-later
// Per-thread COM initialisation for WIC calls made from arbitrary (thread-pool)
// threads. Windows only.
#pragma once

#include <objbase.h>

namespace yaiv::native::wic {

class ThreadComScope {
public:
    ThreadComScope() noexcept {
        const HRESULT hr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        // S_OK / S_FALSE must be balanced; RPC_E_CHANGED_MODE means the thread
        // is already an STA (e.g. a UI thread) — COM is usable, don't uninit.
        initialized_ = SUCCEEDED(hr);
        usable_ = initialized_ || hr == RPC_E_CHANGED_MODE;
    }
    ~ThreadComScope() {
        if (initialized_) {
            ::CoUninitialize();
        }
    }
    ThreadComScope(const ThreadComScope&) = delete;
    ThreadComScope& operator=(const ThreadComScope&) = delete;

    bool Usable() const noexcept { return usable_; }

private:
    bool initialized_ = false;
    bool usable_ = false;
};

}  // namespace yaiv::native::wic
