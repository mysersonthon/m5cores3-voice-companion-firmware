#ifndef SESSION_ARBITER_H
#define SESSION_ARBITER_H

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

enum class DeviceMode : uint8_t {
    kBooting = 0,
    kWifiConfig,
    kUpgrading,
    kMeetingRecording,
    kNotification,
    kConversation,
    kCount
};

class ISessionMode {
public:
    virtual ~ISessionMode() = default;
    virtual DeviceMode mode() const = 0;
    virtual void OnEnter() = 0;
    virtual void OnExit() = 0;
};

class CallbackSessionMode final : public ISessionMode {
public:
    CallbackSessionMode(DeviceMode mode, std::function<void()> on_enter,
                        std::function<void()> on_exit)
        : mode_(mode), on_enter_(std::move(on_enter)), on_exit_(std::move(on_exit)) {}

    DeviceMode mode() const override { return mode_; }
    void OnEnter() override {
        if (on_enter_) {
            on_enter_();
        }
    }
    void OnExit() override {
        if (on_exit_) {
            on_exit_();
        }
    }

private:
    DeviceMode mode_;
    std::function<void()> on_enter_;
    std::function<void()> on_exit_;
};

// Pure C++23 exclusive mode arbiter (zero ESP-IDF/LVGL dependencies).
// Enforces non-reentrant atomic transitions: old->OnExit() strictly finishes
// before new->OnEnter() begins.
class SessionArbiter {
public:
    explicit SessionArbiter(DeviceMode initial_mode = DeviceMode::kBooting);

    void RegisterMode(ISessionMode* mode);
    void RegisterMode(std::unique_ptr<ISessionMode> mode);

    bool SwitchTo(DeviceMode target);
    bool ForceSwitchTo(DeviceMode target);

    bool CanSwitchTo(DeviceMode target) const;
    DeviceMode current_mode() const;
    bool is_transitioning() const;

    static const char* ModeName(DeviceMode mode);

private:
    bool SwitchInternal(DeviceMode target, bool force);
    static bool IsTransitionAllowed(DeviceMode from, DeviceMode to);

    mutable std::mutex mutex_;
    std::array<ISessionMode*, static_cast<size_t>(DeviceMode::kCount)> modes_{};
    std::vector<std::unique_ptr<ISessionMode>> owned_modes_;
    DeviceMode current_mode_ = DeviceMode::kBooting;
    bool transitioning_ = false;
};

#endif  // SESSION_ARBITER_H
