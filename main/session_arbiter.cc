#include "session_arbiter.h"

#include <utility>

SessionArbiter::SessionArbiter(DeviceMode initial_mode) : current_mode_(initial_mode) {}

void SessionArbiter::RegisterMode(ISessionMode* mode) {
    if (mode == nullptr) {
        return;
    }
    const size_t idx = static_cast<size_t>(mode->mode());
    if (idx >= modes_.size()) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    modes_[idx] = mode;
}

void SessionArbiter::RegisterMode(std::unique_ptr<ISessionMode> mode) {
    if (!mode) {
        return;
    }
    ISessionMode* raw = mode.get();
    const size_t idx = static_cast<size_t>(raw->mode());
    if (idx >= modes_.size()) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    modes_[idx] = raw;
    owned_modes_.push_back(std::move(mode));
}

bool SessionArbiter::SwitchTo(DeviceMode target) {
    return SwitchInternal(target, false);
}

bool SessionArbiter::ForceSwitchTo(DeviceMode target) {
    return SwitchInternal(target, true);
}

bool SessionArbiter::CanSwitchTo(DeviceMode target) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (transitioning_) {
        return false;
    }
    return IsTransitionAllowed(current_mode_, target);
}

DeviceMode SessionArbiter::current_mode() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_mode_;
}

bool SessionArbiter::is_transitioning() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return transitioning_;
}

const char* SessionArbiter::ModeName(DeviceMode mode) {
    switch (mode) {
        case DeviceMode::kBooting: return "booting";
        case DeviceMode::kWifiConfig: return "wifi_config";
        case DeviceMode::kUpgrading: return "upgrading";
        case DeviceMode::kMeetingRecording: return "meeting_recording";
        case DeviceMode::kNotification: return "notification";
        case DeviceMode::kConversation: return "conversation";
        case DeviceMode::kCount:
        default:
            return "unknown";
    }
}

bool SessionArbiter::IsTransitionAllowed(DeviceMode from, DeviceMode to) {
    if (from == to) {
        return true;
    }
    if (to == DeviceMode::kBooting || to == DeviceMode::kCount) {
        return false;
    }
    switch (from) {
        case DeviceMode::kBooting:
            return to == DeviceMode::kWifiConfig || to == DeviceMode::kUpgrading ||
                   to == DeviceMode::kConversation || to == DeviceMode::kMeetingRecording;
        case DeviceMode::kWifiConfig:
            return to == DeviceMode::kConversation || to == DeviceMode::kUpgrading;
        case DeviceMode::kUpgrading:
            // Exclusive until explicit ForceSwitchTo on completion/failure.
            return false;
        case DeviceMode::kMeetingRecording:
            // Exclusive: suppresses kNotification, kConversation, etc. until ForceSwitchTo.
            return false;
        case DeviceMode::kNotification:
            return to == DeviceMode::kConversation || to == DeviceMode::kMeetingRecording ||
                   to == DeviceMode::kWifiConfig || to == DeviceMode::kUpgrading;
        case DeviceMode::kConversation:
            return to == DeviceMode::kMeetingRecording || to == DeviceMode::kNotification ||
                   to == DeviceMode::kWifiConfig || to == DeviceMode::kUpgrading;
        case DeviceMode::kCount:
        default:
            return false;
    }
}

bool SessionArbiter::SwitchInternal(DeviceMode target, bool force) {
    if (target == DeviceMode::kCount) {
        return false;
    }
    ISessionMode* old_mode = nullptr;
    ISessionMode* new_mode = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (transitioning_) {
            return false;
        }
        if (current_mode_ == target) {
            return true;
        }
        if (!force && !IsTransitionAllowed(current_mode_, target)) {
            return false;
        }
        transitioning_ = true;
        const size_t old_idx = static_cast<size_t>(current_mode_);
        const size_t new_idx = static_cast<size_t>(target);
        if (old_idx < modes_.size()) {
            old_mode = modes_[old_idx];
        }
        if (new_idx < modes_.size()) {
            new_mode = modes_[new_idx];
        }
    }

    if (old_mode != nullptr) {
        old_mode->OnExit();
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        current_mode_ = target;
    }
    if (new_mode != nullptr) {
        new_mode->OnEnter();
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        transitioning_ = false;
    }
    return true;
}
