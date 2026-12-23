#pragma once

// Windows power throttling ("EcoQoS") for the controller process while its
// window is hidden: Windows then prefers efficient cores and clocks for it.
// No effect (and no error) before Windows 10 1709.

namespace gt {

// on: ask for EcoQoS. off: hand the decision back to Windows, the default.
bool set_process_eco(bool on);
bool process_is_eco();

// Suspends EcoQoS while a child process is created. Microsoft's documentation
// does not say whether a child inherits it, and the engine must never run
// throttled.
class EcoPause {
public:
    EcoPause() : was_eco_(process_is_eco()) {
        if (was_eco_) {
            set_process_eco(false);
        }
    }
    ~EcoPause() {
        if (was_eco_) {
            set_process_eco(true);
        }
    }
    EcoPause(const EcoPause&) = delete;
    EcoPause& operator=(const EcoPause&) = delete;

private:
    bool was_eco_;
};

}  // namespace gt
