// U5.2: the gesture state machine.  One gesture at a time; Escape, a lost capture and
// focus loss are the same cancellation; a release without a press is a no-op.
#include <cstdio>
#include <string>

#include "sg_gesture.h"

using sigflow::viewer::SgGesture;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

}  // namespace

int main() {
    // (a) idle starts idle, and nothing is running.
    {
        SgGesture gesture;
        Check(gesture.Current() == SgGesture::Mode::idle && !gesture.Active(),
              "u5.2/gesture: a canvas starts idle");
        Check(std::string(SgGesture::Name(gesture.Current())) == "idle",
              "u5.2/gesture: the idle state has a name");
    }
    // (b) press, move, release.
    {
        SgGesture gesture;
        Check(gesture.Begin(SgGesture::Mode::move), "u5.2/gesture: a press starts a move");
        Check(gesture.Active() && gesture.Current() == SgGesture::Mode::move,
              "u5.2/gesture: the state says move");
        Check(gesture.End(), "u5.2/gesture: the release ends it");
        Check(!gesture.Active() && gesture.began() == 1 && gesture.ended() == 1,
              "u5.2/gesture: one gesture began and ended",
              std::to_string(gesture.began()) + "/" + std::to_string(gesture.ended()));
    }
    // (c) a second press while one runs is refused, not merged.
    {
        SgGesture gesture;
        Check(gesture.Begin(SgGesture::Mode::drag), "u5.2/gesture: the first press starts");
        Check(!gesture.Begin(SgGesture::Mode::move),
              "u5.2/gesture: a second press is refused while one runs");
        Check(gesture.Current() == SgGesture::Mode::drag,
              "u5.2/gesture: the running gesture keeps its mode");
        Check(gesture.rejected() == 1, "u5.2/gesture: the refusal is counted");
        Check(gesture.End() && !gesture.Active(),
              "u5.2/gesture: the original gesture still ends normally");
    }
    // (d) Escape cancels a running gesture and reports whether it did.
    {
        SgGesture gesture;
        gesture.Begin(SgGesture::Mode::pan);
        Check(gesture.OnEscape(), "u5.2/gesture: Escape cancels the running gesture");
        Check(!gesture.Active() && gesture.cancelled() == 1 && gesture.ended() == 0,
              "u5.2/gesture: a cancel is not an end",
              std::to_string(gesture.cancelled()) + "/" + std::to_string(gesture.ended()));
        Check(!gesture.OnEscape(),
              "u5.2/gesture: Escape while idle does nothing");
    }
    // (e) a lost capture cancels exactly like Escape, in every mode.
    {
        for (const auto mode : {SgGesture::Mode::drag, SgGesture::Mode::move,
                                SgGesture::Mode::pan}) {
            SgGesture gesture;
            gesture.Begin(mode);
            Check(gesture.OnCaptureLost() && !gesture.Active(),
                  std::string("u5.2/gesture: a lost capture cancels ") +
                      SgGesture::Name(mode));
        }
        SgGesture idle;
        Check(!idle.OnCaptureLost(),
              "u5.2/gesture: a lost capture while idle is not a cancellation");
    }
    // (f) focus loss cancels like the others.
    {
        SgGesture gesture;
        gesture.Begin(SgGesture::Mode::move);
        Check(gesture.OnFocusLost() && !gesture.Active(),
              "u5.2/gesture: losing focus cancels the gesture");
    }
    // (g) a release without a press is a no-op, counted but not treated as a gesture.
    {
        SgGesture gesture;
        Check(!gesture.End(), "u5.2/gesture: a stray release does nothing");
        Check(gesture.stray_releases() == 1 && gesture.ended() == 0,
              "u5.2/gesture: the stray release is counted separately");
    }
    // (h) a cancelled gesture does not block the next one.
    {
        SgGesture gesture;
        gesture.Begin(SgGesture::Mode::move);
        gesture.Cancel();
        Check(gesture.Begin(SgGesture::Mode::drag),
              "u5.2/gesture: a new gesture starts after a cancel");
        Check(gesture.Current() == SgGesture::Mode::drag,
              "u5.2/gesture: the new gesture carries its own mode");
    }
    // (i) Mode::idle is not a gesture.
    {
        SgGesture gesture;
        Check(!gesture.Begin(SgGesture::Mode::idle),
              "u5.2/gesture: idle cannot be begun as a gesture");
        Check(!gesture.Active(), "u5.2/gesture: the canvas stays idle");
    }
    // (j) a long sequence keeps the counters consistent.
    {
        SgGesture gesture;
        for (int index = 0; index < 5; ++index) {
            gesture.Begin(SgGesture::Mode::move);
            gesture.End();
        }
        gesture.Begin(SgGesture::Mode::pan);
        gesture.Cancel();
        gesture.End();                          // stray, because the cancel ended it
        Check(gesture.began() == 6 && gesture.ended() == 5 && gesture.cancelled() == 1 &&
                  gesture.stray_releases() == 1,
              "u5.2/gesture: the counters add up",
              std::to_string(gesture.began()) + "/" + std::to_string(gesture.ended()) +
                  "/" + std::to_string(gesture.cancelled()) + "/" +
                  std::to_string(gesture.stray_releases()));
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u5_gesture_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u5_gesture_test passed\n");
    return 0;
}
