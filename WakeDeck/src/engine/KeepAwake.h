// KeepAwake: holds off the Mac's idle system sleep for as long as the object
// lives (alive = held). A Wake & Connect run takes one when it starts and lets
// it go when it ends, so a Mac left alone does not fall asleep in the middle of
// a two-minute wait and stop the checks, the resends and the notification.
// Only idle system sleep is held off: the display may still dim and sleep, and
// closing the lid or choosing Sleep still puts the Mac to sleep.
#pragma once

#include <QString>
#include <functional>
#include <memory>

namespace wakedeck {

class KeepAwake {
public:
    virtual ~KeepAwake() = default;
};

using KeepAwakeFactory = std::function<std::unique_ptr<KeepAwake>(const QString& reason)>;

// The system's hold, an IOKit power assertion of type PreventUserIdleSystemSleep
// named `reason` (src/mac/KeepAwake.mm). Never nullptr; if the system refuses
// the assertion, the object holds nothing and the run goes on as before.
std::unique_ptr<KeepAwake> makeSystemKeepAwake(const QString& reason);

}  // namespace wakedeck
