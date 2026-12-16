#pragma once
#include <cstdint>
#include <vector>

// Frame lock controller (displayPlanes=4): the game starts a frame every N headset frames and each
// pair is shown D headset frames after its frame started. With frameLock=auto it picks N, with a fixed
// N only D. No clock, GPU or OpenXR in here: the caller feeds it frames and pairs and calls Update
// once per headset frame. tests/framelocktest.cpp replays load sequences through it.
// The caller serialises all calls (the bridge: its state lock).
namespace framelock {

constexpr int kMaxAge = 64;  // largest image age tracked (headset frames)
constexpr int kMaxN = 6;

class Controller {
public:
    // Start over (new session, new headset rate, setting changed). fixedN: the setting (> 0: that N,
    // -1: auto).
    void Reset(int fixedN);

    int N() const { return n_; }  // a game frame every N headset frames
    int D() const { return d_; }  // image age (headset frames)

    // One paced game frame. busyMs: from its start to the end of its Present, the time paced away not
    // included (CPU work, and any wait for the GPU). late: it missed its slot.
    void Frame(double busyMs, bool late);
    void GpuFrame(double ms);  // one game frame's measured GPU time (only with profile=1; arrives a few frames later)
    void Pair(int age);        // a pair was shown: the earliest age it could have been shown at
    void Dropped();            // a pair was never shown

    // Frames that say nothing about the load (menu, dashboard): the window starts over. settle: pacing
    // goes on now, and the next ~2 s are not evidence either.
    void Restart(int64_t tick, bool settle);

    // Every headset frame. periodNs: headset frame interval. heldFrames: game frames a pair can wait in
    // the staging sets. spacewarp: a late pair is bridged by warping the one before it once more. Logs
    // each change of N and D.
    void Update(int64_t tick, double periodNs, int heldFrames, bool spacewarp);

private:
    struct Load;  // what a window says
    int  Cap(int n) const;
    Load Judge(int64_t tick, double periodNs) const;
    double LateAt(double slotMs) const;
    void Step(int n, int64_t tick, double periodNs, bool trying, const Load& l, const char* why);
    bool Decide(const Load& l, int64_t tick, double periodNs, bool spacewarp, bool abort);
    void ClearWindow(int64_t tick);

    bool auto_ = true;
    int  n_ = 1, d_ = 2;
    int  held_ = 3;

    // the current window (~2 s)
    int64_t start_ = -1;
    int     age_[kMaxAge + 1]{};
    int     pairs_ = 0, dropped_ = 0, frames_ = 0, late_ = 0;
    std::vector<float> busy_, lateBusy_, gpu_;
    bool    settle_ = false;     // not evidence: the time right after a change

    int  dDown_ = 0;             // windows a smaller D would have done
    int  ageOver_ = 0;           // windows in a row whose pairs needed more than the staging sets hold
    int  bad_ = 0, farOver_ = 0; // windows in a row too slow: by the normal rule / by the one that may go below 30 fps
    int  calm_ = 0, clear_ = 0;  // windows in a row without late frames / with clear headroom for a faster N
    bool trying_ = false;        // a faster N, not yet proven
    int  good_ = 0;              // full good windows at this N
    int64_t since_ = 0;          // when N last changed
    int64_t lastKeptLog_ = -1;
    // per N (a rate that was left for a slower one)
    int64_t hold_[kMaxN + 1]{};   // not tried again before this headset frame (unless there is clear headroom)
    double  backoff_[kMaxN + 1]{};  // seconds of the next hold
    int     fails_[kMaxN + 1]{};  // times it did not hold in a row
};

} // namespace framelock
