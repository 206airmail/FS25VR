// Frame lock controller, see framelock.h. How frameLock=auto decides:
//  - It judges ~2 s windows by the share of late frames and by the load: the median CPU and GPU time
//    of a game frame against the slot. A few single long frames (hitches) are in neither.
//  - Slower: two windows in a row over the tolerated share of late frames (with spacewarp 12%: the pair
//    before is warped once more; without it 5%: each is a judder). Below 30 fps only if the load itself
//    is over the slot (or, where that cannot be told, frames keep coming late for ~8 s: 35 ms each on average).
//  - Faster: after ~4 s if the load leaves clear headroom there; otherwise by trying after ~10 s. A rate
//    that did not hold waits longer each time.
#include "framelock.h"
#include "log.h"

#include <algorithm>
#include <cstdio>

namespace framelock {

namespace {

constexpr double kWindowNs = 2e9;
constexpr double kFloorMs = 1000.0 / 30.0;   // 30 fps: slower only if frames really take longer
// load / slot that fits for sure (the rest: the compositor's GPU work; in the 90 Hz runs the 22.2 ms slot
// was kept without a late frame up to a measured 20.2 ms)
constexpr double kClear = 0.92;
constexpr double kMayFit = 0.97;             // load / slot worth a try
constexpr int    kMaxHitches = 3;            // long frames ignored per window; more are the load
constexpr double kBackoffMin = 30, kBackoffMax = 600;

double Median(std::vector<float> v)
{
    if (v.empty()) return 0;
    auto mid = v.begin() + v.size() / 2;
    std::nth_element(v.begin(), mid, v.end());
    return *mid;
}

double Mean(const std::vector<float>& v)
{
    double s = 0;
    for (float x : v) s += x;
    return v.empty() ? 0 : s / v.size();
}

bool Below30(int n, double periodNs) { return n * periodNs / 1e6 > kFloorMs * 1.01; }

} // namespace

struct Controller::Load {
    double slot = 0;      // ms
    double busy = 0, gpu = 0, load = 0;  // medians (ms); load: the larger
    double mean = 0;      // the larger of the two means (ms)
    double apart = 0;     // frames started this far apart (ms)
    bool   gpuKnown = false;
    int    frames = 0, late = 0, hitches = 0;  // late: without the hitches
    double lateShare = 0;
    double ageShare = 0;  // pairs that needed more frames in flight than the staging sets hold
    int    agePairs = 0;
    double over = 0;      // the larger share
};

int Controller::Cap(int n) const
{
    // largest image age at frame interval n before the game draws over a held pair (exclusive: on the
    // reuse tick itself the game may already be drawing over it)
    return std::min(kMaxAge, held_ * n - 1);
}

void Controller::ClearWindow(int64_t tick)
{
    start_ = tick;
    std::fill(std::begin(age_), std::end(age_), 0);
    pairs_ = dropped_ = frames_ = late_ = 0;
    busy_.clear();
    lateBusy_.clear();
    gpu_.clear();
}

void Controller::Reset(int fixedN)
{
    auto_ = fixedN < 0;
    n_ = fixedN > 0 ? fixedN : 1;
    d_ = 2 * n_;
    ClearWindow(-1);
    settle_ = false;
    dDown_ = ageOver_ = bad_ = farOver_ = calm_ = clear_ = good_ = 0;
    trying_ = false;
    since_ = 0;
    lastKeptLog_ = -1;
    for (int i = 0; i <= kMaxN; i++) {
        hold_[i] = -1;
        backoff_[i] = kBackoffMin;
        fails_[i] = 0;
    }
}

void Controller::Frame(double busyMs, bool late)
{
    frames_++;
    if (late) late_++;
    if (busy_.size() >= 1024) return;  // (a window the compositor does not close)
    busy_.push_back((float)busyMs);
    if (late) lateBusy_.push_back((float)busyMs);
}

void Controller::GpuFrame(double ms)
{
    if (gpu_.size() < 1024) gpu_.push_back((float)ms);
}

void Controller::Pair(int age)
{
    age_[std::clamp(age, 0, kMaxAge)]++;
    pairs_++;
}

void Controller::Dropped() { dropped_++; }

void Controller::Restart(int64_t tick, bool settle)
{
    ClearWindow(tick);
    if (!settle) return;
    settle_ = true;
    bad_ = farOver_ = ageOver_ = calm_ = clear_ = 0;
}

Controller::Load Controller::Judge(int64_t tick, double periodNs) const
{
    Load l;
    l.slot = n_ * periodNs / 1e6;
    l.frames = frames_;
    l.busy = Median(busy_);
    l.gpuKnown = !gpu_.empty() && gpu_.size() * 2 >= (size_t)frames_;
    l.gpu = l.gpuKnown ? Median(gpu_) : 0;
    l.load = std::max(l.busy, l.gpu);
    l.mean = std::max(Mean(busy_), l.gpuKnown ? Mean(gpu_) : 0.0);
    l.apart = (double)(tick - start_) * periodNs / 1e6 / std::max(1, frames_);
    const double hitch = 2 * std::max(l.load, l.slot);
    for (float b : lateBusy_)
        if (b > hitch) l.hitches++;
    if (l.hitches > kMaxHitches) l.hitches = 0;
    l.late = late_ - l.hitches;
    l.lateShare = (double)l.late / std::max(1, frames_);
    const int n = pairs_ + dropped_;
    if (n >= 10) {
        l.agePairs = dropped_;
        for (int a = Cap(n_) + 1; a <= kMaxAge; a++) l.agePairs += age_[a];
        l.ageShare = (double)l.agePairs / n;
    }
    l.over = std::max(l.lateShare, l.ageShare);
    return l;
}

// What the log says about a window's load: "GPU 19.5 ms, game thread
// 12.0 ms per frame, slot 22.2 ms; 4 of 88 frames late" (game thread: its waits for the GPU too)
static void Describe(char* out, size_t size, double gpu, bool gpuKnown, double busy, double slot, int late, int frames,
                     int hitches, double ageShare)
{
    char g[32] = "GPU not measured", h[48] = "", a[64] = "";
    if (gpuKnown) snprintf(g, sizeof(g), "GPU %.1f ms", gpu);
    if (hitches) snprintf(h, sizeof(h), ", %d hitch%s ignored", hitches, hitches > 1 ? "es" : "");
    if (ageShare > 0.005) snprintf(a, sizeof(a), ", %.0f%% of pairs too old to hold", 100 * ageShare);
    snprintf(out, size, "%s, game thread %.1f ms per frame, slot %.1f ms; %d of %d frames late%s%s", g, busy, slot, late, frames,
             h, a);
}

// share of this window's frames that would not fit a slot of that length (a few always may)
double Controller::LateAt(double slotMs) const
{
    auto share = [&](const std::vector<float>& v) {
        const auto n = std::count_if(v.begin(), v.end(), [&](float ms) { return ms > slotMs; });
        return n > kMaxHitches ? (double)n / v.size() : 0.0;
    };
    return std::max(share(busy_), share(gpu_));
}

void Controller::Step(int n, int64_t tick, double periodNs, bool trying, const Load& l, const char* why)
{
    // a rate that did not hold for 30 s waits longer before its next try
    if (n > n_ && (trying_ || (double)(tick - since_) * periodNs < 30e9)) {
        // (30 fps is worth a try every minute)
        const double wait = Below30(n, periodNs) && !Below30(n_, periodNs) ? std::min(60.0, backoff_[n_]) : backoff_[n_];
        hold_[n_] = tick + (int64_t)(wait * 1e9 / periodNs);
        backoff_[n_] = std::min(kBackoffMax, backoff_[n_] * 2);
        fails_[n_]++;
    }
    n_ = n;
    since_ = tick;
    trying_ = trying;
    settle_ = true;
    bad_ = farOver_ = calm_ = clear_ = good_ = ageOver_ = 0;
    const double hz = 1e9 / periodNs;
    char d[256];
    Describe(d, sizeof(d), l.gpu, l.gpuKnown, l.busy, l.slot, l.late, l.frames, l.hitches, l.ageShare);
    Log("frame lock: %s%.1f fps (every %d headset frames at %.1f Hz): %s: %s", trying ? "trying " : "", hz / n_, n_, hz,
        why, d);
}

// frameLock=auto: true if N changed. abort: called in the middle of a window of a failing try.
bool Controller::Decide(const Load& l, int64_t tick, double periodNs, bool spacewarp, bool abort)
{
    const double ms = periodNs / 1e6;
    const double tolerated = spacewarp ? 0.12 : 0.05;
    const int few = spacewarp ? 4 : 2;  // fewer late frames than this are no verdict
    const bool over = l.over > tolerated && std::max(l.late, l.agePairs) >= few;
    const bool fits = l.gpuKnown && l.load <= kClear * l.slot;

    if (n_ < kMaxN) {
        int next = n_ + 1;
        const char* why = nullptr;
        if (!Below30(next, periodNs)) {
            bad_ = over ? bad_ + 1 : 0;
            // a measured load that fits gets more time with spacewarp (a game still loading things in);
            // a try, or most frames late, needs no second window
            const int need = spacewarp && fits ? (trying_ ? 2 : 4) : trying_ || l.lateShare > 0.5 ? 1 : 2;
            if (abort || bad_ >= need) {
                why = l.load > l.slot ? "the load does not fit" : "too many late frames";
                // straight to the rate the measured load fits, but not below 30 fps in one go
                while (l.gpuKnown && l.load > next * ms && !Below30(next + 1, periodNs)) next++;
            }
        } else {
            bad_ = over && l.load > std::max(l.slot, kFloorMs) && l.mean > kFloorMs ? bad_ + 1 : 0;
            // uneven frames without spacewarp: the mean decides. GPU not measured: a game that waits for
            // the GPU fills its slots and still comes late, so frames 35 ms apart (the game thread's own
            // time stays under the slot then). So do pairs that cannot be shown at all
            const bool far = (over && l.apart >= 35 &&
                              (l.gpuKnown ? !spacewarp && l.mean > kFloorMs : l.busy >= 0.9 * l.slot)) ||
                             l.ageShare >= 0.5;
            farOver_ = far ? farOver_ + 1 : 0;
            if (bad_ >= (trying_ ? 1 : 2)) {
                why = "the load does not fit";
                while (next < kMaxN && l.load > next * ms) next++;
            } else if (farOver_ >= (trying_ ? 2 : 4)) {
                why = "too many late frames for too long";
            }
        }
        if (why) {
            Step(next, tick, periodNs, false, l, why);
            return true;
        }
    }

    const double hz = 1e9 / periodNs;
    if (over || l.hitches >= 2) {  // not a reason to go slower (yet): say so, at most every 10 s
        if (lastKeptLog_ < 0 || (double)(tick - lastKeptLog_) * periodNs >= 10e9) {
            lastKeptLog_ = tick;
            char d[256];
            Describe(d, sizeof(d), l.gpu, l.gpuKnown, l.busy, l.slot, l.late, l.frames, l.hitches, l.ageShare);
            Log("frame lock: %.1f fps kept: %s", hz / n_, d);
        }
    }
    if (over) {
        good_ = calm_ = clear_ = 0;
        return false;
    }
    if (pairs_ + dropped_ < 10) {
        calm_ = clear_ = 0;
        return false;
    }
    good_++;
    if (trying_ && good_ >= 5) {
        trying_ = false;
        Log("frame lock: %.1f fps holds", hz / n_);
    }
    if (good_ == 30) {  // ~60 s: past failures no longer count
        backoff_[n_] = kBackoffMin;
        fails_[n_] = 0;
    }
    if (n_ <= 1) return false;

    // faster?
    int older = dropped_;  // pairs that could not wait that long at n - 1
    for (int a = Cap(n_ - 1) + 1; a <= kMaxAge; a++) older += age_[a];
    const int t = n_ - 1;
    const bool to30 = Below30(n_, periodNs) && !Below30(t, periodNs);  // (kept there with any share of late frames)
    // (this window's late frames are within what is tolerated; so would be those at the faster rate)
    const bool calm = older <= std::max((double)kMaxHitches, tolerated * (pairs_ + dropped_)) &&
                      (to30 || LateAt(t * ms) <= tolerated);
    // (below 30 fps anything that may fit is worth going back for)
    auto clearAt = [&](int n) {
        return n >= 1 && l.gpuKnown && l.load <= (Below30(n_, periodNs) && !Below30(n, periodNs) && Below30(n + 1, periodNs)
                                                      ? kMayFit : kClear) * n * ms;
    };
    calm_ = calm && l.load <= kMayFit * t * ms ? calm_ + 1 : 0;
    clear_ = calm && clearAt(t) ? clear_ + 1 : 0;
    int to = t;  // back to 30 fps in one go
    while (clear_ && Below30(to, periodNs) && clearAt(to - 1)) to--;
    const bool clear = clear_ >= std::min(64, 2 << std::min(std::max(fails_[t], fails_[to]), 5));
    if (clear || (!trying_ && calm_ >= 5 && tick >= hold_[t])) {
        if (!clear) to = t;
        Step(to, tick, periodNs, true, l, clear ? "headroom" : "it may fit");
        return true;
    }
    return false;
}

void Controller::Update(int64_t tick, double periodNs, int heldFrames, bool spacewarp)
{
    held_ = heldFrames;
    if (start_ < 0) start_ = tick;
    bool abort = false;  // a try that clearly fails ends at once
    if (auto_ && trying_ && late_ >= 4 && !Below30(n_ + 1, periodNs)) {
        const Load l = Judge(tick, periodNs);
        abort = spacewarp ? l.late >= 8 && l.lateShare > 0.25 : l.late >= 4;
    }
    if (!abort && (double)(tick - start_) * periodNs < kWindowNs) return;
    if (settle_ && !abort) {
        settle_ = false;
        ClearWindow(tick);
        return;
    }
    settle_ = false;
    const int n = pairs_ + dropped_;
    if (!abort && n < 10 && frames_ < 10) {  // too little to judge (paused, loading): start over
        bad_ = farOver_ = calm_ = clear_ = 0;
        ClearWindow(tick);
        return;
    }
    int need = n >= 10 ? kMaxAge + 1 : 0, sum = 0;  // D: the age ~97% of the pairs were ready for (dropped: never)
    for (int a = 0; a <= kMaxAge && n >= 10; a++) {
        sum += age_[a];
        if (sum >= 0.97 * n) {
            need = a;
            break;
        }
    }
    bool keepD = n < 10;
    if (auto_) {
        ageOver_ = need > Cap(n_) ? ageOver_ + 1 : 0;
        if (ageOver_ == 1) keepD = true;  // one window with pairs far too old is a hitch
        const int from = n_;
        if (Decide(Judge(tick, periodNs), tick, periodNs, spacewarp, abort) && n_ > from)
            keepD = true;  // this window's ages belong to the rate it left
    }
    const int cap = Cap(n_);
    need = keepD ? d_ : std::clamp(need, 1, cap);
    if (need > d_) {
        d_ = need;
        dDown_ = 0;
        Log("frame lock: first image age %d headset frames (%.1f ms)", d_, d_ * periodNs / 1e6);
    } else if (need < d_ && ++dDown_ >= 5) {
        d_ = need;
        dDown_ = 0;
        Log("frame lock: first image age %d headset frames (%.1f ms)", d_, d_ * periodNs / 1e6);
    } else if (need >= d_) {
        dDown_ = 0;
    }
    d_ = std::min(d_, cap);
    ClearWindow(tick);
}

} // namespace framelock
