// The system's KeepAwake: an IOKit power assertion. See IOPMLib.h:
// kIOPMAssertPreventUserIdleSystemSleep "Prevents the system from sleeping
// automatically due to a lack of user activity... The display may dim and idle
// sleep while [it] is enabled... The system may still sleep for lid close,
// Apple menu, low battery, or other sleep reasons."
#include "engine/KeepAwake.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/pwr_mgt/IOPMLib.h>

namespace wakedeck {
namespace {

class SystemKeepAwake final : public KeepAwake {
public:
    explicit SystemKeepAwake(const QString& reason) {
        CFStringRef name = reason.left(128).toCFString();  // the name may be at most 128 characters
        if (IOPMAssertionCreateWithName(kIOPMAssertPreventUserIdleSystemSleep, kIOPMAssertionLevelOn, name, &id_) !=
            kIOReturnSuccess) {
            id_ = kIOPMNullAssertionID;  // refused: hold nothing, the run goes on as before
        }
        CFRelease(name);
    }
    ~SystemKeepAwake() override {
        if (id_ != kIOPMNullAssertionID) IOPMAssertionRelease(id_);
    }
    SystemKeepAwake(const SystemKeepAwake&) = delete;
    SystemKeepAwake& operator=(const SystemKeepAwake&) = delete;

private:
    IOPMAssertionID id_ = kIOPMNullAssertionID;
};

}  // namespace

std::unique_ptr<KeepAwake> makeSystemKeepAwake(const QString& reason) {
    return std::make_unique<SystemKeepAwake>(reason);
}

}  // namespace wakedeck
