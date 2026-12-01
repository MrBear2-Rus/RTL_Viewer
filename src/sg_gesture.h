#pragma once

#include <string>

namespace sigflow::viewer {

// U5.2: the canvas gesture state machine, with no wx dependency so it can be tested.
//
// One gesture at a time; a gesture ends on release, is cancelled by Escape, by a lost
// mouse capture or by focus leaving the canvas, and a second press while one is running
// is ignored rather than starting a competing gesture.
class SgGesture {
public:
    enum class Mode { idle, drag, move, pan };

    static const char* Name(Mode mode) {
        switch (mode) {
            case Mode::drag: return "drag";
            case Mode::move: return "move";
            case Mode::pan: return "pan";
            default: return "idle";
        }
    }

    Mode Current() const { return mode_; }

    // Returns false when a gesture is already running: the caller must not start a
    // second one, and must not capture the mouse twice.
    bool Begin(Mode mode) {
        if (mode == Mode::idle) return false;
        if (mode_ != Mode::idle) {
            rejected_ += 1;
            return false;
        }
        mode_ = mode;
        began_ += 1;
        return true;
    }

    // Ends the running gesture.  A release without a press is a no-op, not an error:
    // the mouse can be released outside the canvas.
    bool End() {
        if (mode_ == Mode::idle) {
            stray_releases_ += 1;
            return false;
        }
        mode_ = Mode::idle;
        ended_ += 1;
        return true;
    }

    // Cancels the running gesture.  Returns true when something was actually running, so
    // the caller knows whether it has to repaint.
    bool Cancel() {
        if (mode_ == Mode::idle) return false;
        mode_ = Mode::idle;
        cancelled_ += 1;
        return true;
    }

    bool Active() const { return mode_ != Mode::idle; }

    // Escape, a lost capture and focus loss all have to behave the same way: cancel what
    // runs, do nothing when idle.
    bool OnEscape() { return Cancel(); }
    bool OnCaptureLost() { return Cancel(); }
    bool OnFocusLost() { return Cancel(); }

    int began() const { return began_; }
    int ended() const { return ended_; }
    int cancelled() const { return cancelled_; }
    int rejected() const { return rejected_; }
    int stray_releases() const { return stray_releases_; }

private:
    Mode mode_ = Mode::idle;
    int began_ = 0;
    int ended_ = 0;
    int cancelled_ = 0;
    int rejected_ = 0;
    int stray_releases_ = 0;
};

}  // namespace sigflow::viewer
