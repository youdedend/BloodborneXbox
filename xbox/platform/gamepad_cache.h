// SPDX-License-Identifier: GPL-3.0-or-later
// Event-driven WinRT Gamepad / RawGameController cache (#63).
//
// Calling `Gamepad::Gamepads()` or `RawGameController::RawGameControllers()` at
// 60 Hz on `ui-main` (ASTA) marshals across COM into the Xbox Gaming Input
// Service (GIP) every frame and can stall `ui-main` whenever GIP or an MTA
// worker is contended. Instead, `InitGamepadInput()` seeds the initial list
// once at boot and subscribes to `GamepadAdded` / `GamepadRemoved` /
// `RawGameControllerAdded` / `RawGameControllerRemoved`, so per-frame input on
// `ui-main` (`MaskFromPad()`) and guest HLE (`host_pad_poll()`) only copies a
// cached agile handle in RAM and calls `GetCurrentReading()`.
#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

#include <winrt/Windows.Gaming.Input.h>

namespace bbx::platform {

class GamepadCache {
public:
    using Gamepad = winrt::Windows::Gaming::Input::Gamepad;
    using RawGameController = winrt::Windows::Gaming::Input::RawGameController;

    static GamepadCache& Instance() {
        static GamepadCache instance;
        return instance;
    }

    void SeedInitial(std::uint32_t* out_pads = nullptr, std::uint32_t* out_raws = nullptr) {
        std::vector<Gamepad> pads;
        std::vector<RawGameController> raws;
        Gamepad converted{nullptr};
        try {
            const auto gp = Gamepad::Gamepads();
            const std::uint32_t n = gp.Size();
            pads.reserve(n);
            for (std::uint32_t i = 0; i < n; ++i) {
                if (const Gamepad p = gp.GetAt(i)) pads.push_back(p);
            }
            const auto rg = RawGameController::RawGameControllers();
            const std::uint32_t rn = rg.Size();
            raws.reserve(rn);
            for (std::uint32_t i = 0; i < rn; ++i) {
                if (const RawGameController r = rg.GetAt(i)) raws.push_back(r);
            }
            if (pads.empty() && !raws.empty()) {
                converted = Gamepad::FromGameController(raws.front());
            }
        } catch (...) {
        }

        std::lock_guard<std::mutex> lk(mu_);
        pads_ = std::move(pads);
        raw_pads_ = std::move(raws);
        fallback_pad_ = converted;
        UpdateCountsLocked(out_pads, out_raws);
    }

    std::uint32_t OnGamepadAdded(const Gamepad& pad) {
        std::lock_guard<std::mutex> lk(mu_);
        if (pad) {
            bool exists = false;
            for (const auto& p : pads_) {
                if (p == pad) {
                    exists = true;
                    break;
                }
            }
            if (!exists) pads_.push_back(pad);
        }
        std::uint32_t pads = 0;
        UpdateCountsLocked(&pads, nullptr);
        return pads;
    }

    void OnGamepadRemoved(const Gamepad& pad, std::uint32_t* out_pads = nullptr,
                          std::uint32_t* out_total = nullptr) {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto it = pads_.begin(); it != pads_.end();) {
            if (*it == pad) {
                it = pads_.erase(it);
            } else {
                ++it;
            }
        }
        std::uint32_t pads = 0;
        std::uint32_t raws = 0;
        UpdateCountsLocked(&pads, &raws);
        if (out_pads != nullptr) *out_pads = pads;
        if (out_total != nullptr) *out_total = pads + raws;
    }

    std::uint32_t OnRawAdded(const RawGameController& raw) {
        Gamepad converted{nullptr};
        if (raw) {
            try {
                converted = Gamepad::FromGameController(raw);
            } catch (...) {
            }
        }
        std::lock_guard<std::mutex> lk(mu_);
        if (raw) {
            bool exists = false;
            for (const auto& r : raw_pads_) {
                if (r == raw) {
                    exists = true;
                    break;
                }
            }
            if (!exists) raw_pads_.push_back(raw);
            if (!fallback_pad_ && converted) fallback_pad_ = converted;
        }
        std::uint32_t raws = 0;
        UpdateCountsLocked(nullptr, &raws);
        return raws;
    }

    std::uint32_t OnRawRemoved(const RawGameController& raw) {
        Gamepad next_converted{nullptr};
        RawGameController candidate{nullptr};
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (auto it = raw_pads_.begin(); it != raw_pads_.end();) {
                if (*it == raw) {
                    it = raw_pads_.erase(it);
                } else {
                    ++it;
                }
            }
            fallback_pad_ = nullptr;
            if (!raw_pads_.empty()) candidate = raw_pads_.front();
        }
        if (candidate) {
            try {
                next_converted = Gamepad::FromGameController(candidate);
            } catch (...) {
            }
        }
        std::lock_guard<std::mutex> lk(mu_);
        if (!raw_pads_.empty() && raw_pads_.front() == candidate) {
            fallback_pad_ = next_converted;
        }
        std::uint32_t raws = 0;
        UpdateCountsLocked(nullptr, &raws);
        return raws;
    }

    void Primary(Gamepad* out_pad, RawGameController* out_raw = nullptr) const {
        std::lock_guard<std::mutex> lk(mu_);
        if (out_pad != nullptr) {
            *out_pad = !pads_.empty() ? pads_.front() : fallback_pad_;
        }
        if (out_raw != nullptr) {
            *out_raw = !raw_pads_.empty() ? raw_pads_.front() : RawGameController{nullptr};
        }
    }

    [[nodiscard]] bool AnyConnected() const {
        return total_count_.load(std::memory_order_acquire) != 0;
    }

private:
    GamepadCache() = default;

    void UpdateCountsLocked(std::uint32_t* out_pads, std::uint32_t* out_raws) {
        const auto p = static_cast<std::uint32_t>(pads_.size());
        const auto r = static_cast<std::uint32_t>(raw_pads_.size());
        total_count_.store(p + r, std::memory_order_release);
        if (out_pads != nullptr) *out_pads = p;
        if (out_raws != nullptr) *out_raws = r;
    }

    mutable std::mutex mu_;
    std::vector<Gamepad> pads_;
    std::vector<RawGameController> raw_pads_;
    Gamepad fallback_pad_{nullptr};
    std::atomic<std::uint32_t> total_count_{0};
};

}  // namespace bbx::platform
