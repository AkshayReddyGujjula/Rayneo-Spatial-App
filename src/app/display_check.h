#pragma once

// When the housekeeping thread has to ask Windows in depth about its displays.
//
// Finding a display by its monitor id lists every adapter and monitor Windows
// knows: 6 to 17 million CPU cycles with three virtual displays on the laptop,
// up to six times a second after a start, although hardly anything ever changes.
// A signature of the active displays (active_display_signature(): names,
// places, rates) costs about 0.3 million. So the full check runs when the
// signature differs from the one it last found in order, and now and then
// anyway in case something changed without a trace.
//
// The signature is taken before the full check. A change in the middle of the
// check is therefore seen as a change on the next turn.

#include <string>
#include <utility>

namespace gt {

class DisplayCheck {
public:
    // full() returns whether everything is in order. While it is not, it runs
    // on every turn, as if there were no signature.
    template <typename Full>
    void run(double now_s, std::wstring signature, double at_least_every_s, Full&& full) {
        if (in_order_ && signature == signature_ && now_s - checked_s_ < at_least_every_s) return;
        in_order_ = std::forward<Full>(full)();
        signature_ = std::move(signature);
        checked_s_ = now_s;
    }

    // Windows announced a change: do not trust the signature this time.
    void reset() { in_order_ = false; }

private:
    bool in_order_ = false;
    std::wstring signature_;
    double checked_s_ = 0.0;
};

}  // namespace gt
