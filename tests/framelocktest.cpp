// Offline test of the frame lock controller (src/framelock.cpp, compiled in as it is): a small model of
// the game, its GPU queue and the headset clock runs load sequences through the old controller (a copy
// of the one before the load-based rule, OldController) and the new one and prints what each decides.
// Not part of the mod.
//
//   cmake --build build --target framelocktest
//   framelocktest [-v]      -v: the new controller's log lines too. Exit code 1 if a check fails
//
// The sequences use numbers from 90 Hz headset runs (run14 = menu closed at 19:17 and so on). The model
// is not the game: it shows the decisions, not what the headset shows.
#include "framelock.h"
#include "log.h"

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <functional>
#include <random>
#include <string>
#include <vector>

static bool   g_print = false;
static double g_now = 0;

void Log(const char* fmt, ...)
{
    if (!g_print) return;
    va_list a;
    va_start(a, fmt);
    printf("        %6.1f s  ", g_now);
    vprintf(fmt, a);
    va_end(a);
    printf("\n");
}

namespace {

// The controller as it was (src/xr.cpp LockControl, main fe7042e), its globals as members.
struct OldController {
    static constexpr int kMaxAge = 64;
    int     setting = -1, held = 3;
    int     lockN = 1, lockD = 2;
    int64_t winStart = -1;
    int     winAge[kMaxAge + 1]{};
    int     winPairs = 0, winDropped = 0, winFrames = 0, winOverruns = 0;
    int     nDownStreak = 0, dDownStreak = 0;
    int64_t nHold[7];
    double  nBackoff[7];
    bool    probing = false, probeGrace = false;
    int     probeGood = 0;

    explicit OldController(int s) : setting(s)
    {
        lockN = s > 0 ? s : 1;
        lockD = 2 * lockN;
        for (int i = 0; i < 7; i++) nHold[i] = -1, nBackoff[i] = 30;
    }
    int  N() const { return lockN; }
    int  D() const { return lockD; }
    void Frame(double, bool late) { winFrames++, winOverruns += late; }
    void GpuFrame(double) {}
    void Pair(int age) { winAge[age]++, winPairs++; }
    void Dropped() { winDropped++; }
    void Resume(int64_t) {}
    void DashClosed(int64_t tick) { ResetWindow(tick), probeGrace = true; }
    int  StagingCap(int n) const { return std::min(kMaxAge, held * n - 1); }
    void ResetWindow(int64_t tick)
    {
        winStart = tick;
        std::fill(std::begin(winAge), std::end(winAge), 0);
        winPairs = winDropped = winFrames = winOverruns = 0;
    }
    void Update(int64_t tick, double period, int h, bool)
    {
        held = h;
        if (winStart < 0) winStart = tick;
        const bool abort = probing && winOverruns >= 4 && setting < 0;
        if (!abort && (double)(tick - winStart) * period < 2e9) return;
        if (probeGrace && !abort) {
            probeGrace = false;
            ResetWindow(tick);
            return;
        }
        probeGrace = false;
        const int n = winPairs + winDropped;
        const int cap = StagingCap(lockN);
        if (n < 10 && winFrames < 10) nDownStreak = 0;
        if (abort || n >= 10 || winFrames >= 10) {
            int need = n >= 10 ? kMaxAge + 1 : 0, sum = 0;
            for (int a = 0; a <= kMaxAge; a++) {
                sum += winAge[a];
                if (n < 10) break;
                if (sum >= 0.97 * n) {
                    need = a;
                    break;
                }
            }
            const double overrun = (double)winOverruns / std::max(1, winFrames);
            bool stepped = false;
            if (setting < 0) {
                const bool bad = abort || (overrun > 0.05 && winOverruns > 1) || need > cap;
                if (bad) nDownStreak = 0;
                if (bad && lockN < 6) {
                    if (probing) {
                        nHold[lockN] = tick + (int64_t)(nBackoff[lockN] * 1e9 / period);
                        nBackoff[lockN] = std::min(600.0, nBackoff[lockN] * 2);
                    }
                    lockN++;
                    probing = false;
                    probeGrace = true;
                    stepped = true;
                } else if (!bad) {
                    if (probing && n >= 10 && ++probeGood >= 5) {
                        probing = false;
                        nBackoff[lockN] = 30;
                    }
                    const int t = lockN - 1;
                    if (!probing && n >= 10 && t >= 1 && winOverruns <= 1 && tick >= nHold[t] && need <= StagingCap(t)) {
                        if (++nDownStreak >= 5) {
                            lockN = t;
                            probing = true;
                            probeGood = 0;
                            probeGrace = true;
                            nDownStreak = 0;
                        }
                    } else {
                        nDownStreak = 0;
                    }
                }
            }
            const int capNow = StagingCap(lockN);
            need = n >= 10 && !stepped ? std::clamp(need, 1, capNow) : lockD;
            if (need > lockD) {
                lockD = need;
                dDownStreak = 0;
            } else if (need < lockD && ++dDownStreak >= 5) {
                lockD = need;
                dDownStreak = 0;
            } else if (need >= lockD) {
                dDownStreak = 0;
            }
            lockD = std::min(lockD, capNow);
        }
        ResetWindow(tick);
    }
};

struct NewController : framelock::Controller {
    int setting;
    explicit NewController(int s) : setting(s) { Reset(s); }
    void Resume(int64_t tick)
    {
        if (setting < 0) Restart(tick, true);  // (as NextSlot does)
    }
    void DashClosed(int64_t tick) { Restart(tick, true); }
};

// ---------------------------------------------------------------- the model

struct Work { double cpu, gpu; };  // ms of one game frame

struct Scenario {
    const char* name;
    double seconds;
    std::function<Work(double t, int frame)> work;  // cpu < 0: no VR view (menu) for -cpu ms
    double hz = 90;
    bool spacewarp = true;
    bool gpuTimed = true;
    double countFrom = 0;  // late frames counted from here (s)
};

struct Result {
    std::vector<std::pair<double, int>> steps;  // when, N from then on
    double fps = 0;       // shown pairs per second
    double lateShare = 0;
    int    maxN = 0, finalN = 0;
    double atN[7]{};      // share of the time
};

// Open slots as NextSlot hands them out; the game's Present waits until the GPU has finished the frame
// before; a pair is ready at the first headset frame after its GPU work.
template <class C> Result Run(const Scenario& sc, int setting)
{
    C c(setting);
    Result r;
    const double tickMs = 1000 / sc.hz, phase = 1;
    int64_t tick = 0, slot = 0;
    double gpuEnd = 0, lastGpuEnd = 0;
    struct Ev { double at; int age; };
    std::vector<Ev> ready;
    int frames = 0, late = 0, pairs = 0, n = c.N();
    r.steps.push_back({0, n});
    auto advance = [&](double until) {  // headset frames up to the time
        while ((tick + 1) * tickMs <= until) {
            tick++;
            g_now = tick * tickMs / 1000;
            for (size_t i = 0; i < ready.size();)
                if (ready[i].at <= tick * tickMs) c.Pair(std::min(ready[i].age, 64)), pairs++, ready.erase(ready.begin() + i);
                else i++;
            c.Update(tick, tickMs * 1e6, 3, sc.spacewarp);
            r.atN[c.N()] += tickMs / 1000 / sc.seconds;
            if (c.N() != n) r.steps.push_back({g_now, n = c.N()});
        }
    };
    for (int f = 0;; f++) {
        const double start = slot * tickMs + phase;
        if (start > sc.seconds * 1000) break;
        const Work w = sc.work(start / 1000, f);
        if (w.cpu < 0) {
            advance(start - w.cpu);
            slot = tick + 1;
            gpuEnd = lastGpuEnd = 0;
            c.Resume(tick);
            continue;
        }
        lastGpuEnd = gpuEnd;
        gpuEnd = std::max(gpuEnd, start + std::min(3.0, w.cpu)) + w.gpu;
        const double end = std::max(start + w.cpu, lastGpuEnd);  // Present returns
        ready.push_back({gpuEnd, (int)(std::ceil(gpuEnd / tickMs) - slot)});
        advance(end);
        const int64_t next = slot + c.N();
        const bool isLate = next * tickMs + phase < end;
        if (sc.gpuTimed) c.GpuFrame(w.gpu);
        c.Frame(end - start, isLate);
        if (start >= sc.countFrom * 1000) frames++, late += isLate;
        slot = isLate ? (int64_t)std::ceil((end - phase) / tickMs) : next;
        advance(slot * tickMs + phase);
    }
    r.fps = pairs / sc.seconds;
    r.lateShare = (double)late / std::max(1, frames);
    r.finalN = n;
    for (auto& s : r.steps) r.maxN = std::max(r.maxN, s.second);
    return r;
}

double Noise(int f, int salt)  // -1..1, the same for both controllers
{
    uint32_t h = (uint32_t)f * 2654435761u ^ (uint32_t)salt * 40503u;
    h ^= h >> 15, h *= 2246822519u, h ^= h >> 13;
    return (h & 0xffff) / 32767.5 - 1;
}

int g_failed = 0;
void Check(bool ok, const char* what)
{
    printf("    %s  %s\n", ok ? "ok    " : "FAILED", what);
    if (!ok) g_failed++;
}

void Print(const char* who, const Result& r, double hz)
{
    printf("    %s: %.1f game frames/s, %.1f%% of slots late; ", who, r.fps, 100 * r.lateShare);
    const size_t show = 14;
    for (size_t i = 0; i < r.steps.size() && i < show; i++)
        printf("%s%.0f s %.4g fps", i ? ", " : "", r.steps[i].first, hz / r.steps[i].second);
    if (r.steps.size() > show) printf(", ... (%zu changes)", r.steps.size() - 1);
    printf("\n");
}

struct Both { Result o, n; };
Both Compare(const Scenario& sc, bool verbose)
{
    printf("\n%s (%.0f Hz, spacewarp %s, GPU time %s)\n", sc.name, sc.hz, sc.spacewarp ? "on" : "off",
           sc.gpuTimed ? "measured" : "not measured");
    Both b;
    b.o = Run<OldController>(sc, -1);
    g_print = verbose;
    b.n = Run<NewController>(sc, -1);
    g_print = false;
    Print("old", b.o, sc.hz);
    Print("new", b.n, sc.hz);
    return b;
}

// One ~2 s window as a log line gives it, between good ones, with the controller at that N: what it does.
struct LogWindow { const char* from; int n, frames, late; double gpu; };
template <class C> int After(const LogWindow& w)
{
    C c(-1);
    int64_t tick = 0;
    auto window = [&](int frames, int late, double gpu) {
        for (int i = 0; i < 180; i++) {  // (a window is 180 headset frames)
            if (i * frames / 180 != (i + 1) * frames / 180) {
                const bool l = late > 0 && (i % 6 == 0 || 180 - i <= late * 4);
                late -= l;
                c.Frame(l ? c.N() * 1000.0 / 90 + 2 : 8, l);
                c.GpuFrame(gpu);
                c.Pair(w.n + (l ? 1 : 0));
            }
            c.Update(++tick, 1e9 / 90, 3, true);
        }
    };
    c.Update(++tick, 1e9 / 90, 3, true);
    for (int i = 0; i < 20 && c.N() < w.n; i++) window(60, 40, c.N() * 1000.0 / 90 + 1);
    if (c.N() != w.n) return -1;
    window(60, 0, w.gpu);  // (settling)
    window(60, 0, w.gpu);
    window(w.frames, w.late, w.gpu);
    return c.N();
}

void LogWindows()
{
    const LogWindow rows[] = {
        {"run14 19:12:10", 2, 84, 13, 21.9}, {"run14 19:15:05", 2, 86, 7, 19.5},  {"run14 19:17:12", 3, 27, 2, 26.8},
        {"run14 19:17:16", 4, 25, 2, 19.5},  {"run16 23:08:14", 2, 81, 18, 21.6}, {"run16 23:08:59", 3, 55, 4, 19.6},
        {"run17 23:17:57", 2, 76, 29, 24.8}, {"run17 23:19:43", 2, 87, 5, 19.8},  {"run17 (5 of 59)", 3, 59, 5, 21.9},
    };
    printf("\nsingle windows from the logs (late frames of slots, GPU ms of the 10 s around), good ones before: fps after\n");
    int oldDown = 0, newKept = 0;
    for (const LogWindow& w : rows) {
        const int o = After<OldController>(w), n = After<NewController>(w);
        printf("    %-16s %2d of %2d late at %4.1f fps, GPU %.1f ms:  old %4.1f, new %4.1f\n", w.from, w.late, w.frames, 90.0 / w.n,
               w.gpu, 90.0 / o, 90.0 / n);
        oldDown += o > w.n, newKept += n == w.n;
    }
    Check(oldDown == 9 && newKept == 9, "old went slower on each of them, new on none (one window is no verdict)");
}

// A fixed frameLock must not behave differently from before: the same random input to both.
void FixedIsUnchanged()
{
    printf("\nfixed frameLock 1..6: N and D of old and new on the same random frames and pairs\n");
    std::mt19937 rng(7);
    auto rnd = [&](int n) { return (int)(rng() % (unsigned)n); };
    int64_t checked = 0, changes = 0, differ = 0;
    for (int set = 1; set <= 6; set++)
        for (int run = 0; run < 40; run++) {
            OldController o(set);
            NewController c(set);
            int typical = 1 + rnd(4 * set), badPct = rnd(30), lastD = 0, held = 3 + rnd(3);
            for (int64_t t = 0; t < 9000; t++) {
                if (rnd(900) == 0) typical = 1 + rnd(4 * set), badPct = rnd(30);
                if (rnd(4000) == 0) o.DashClosed(t), c.DashClosed(t);
                if (rnd(3000) == 0) o.Resume(t), c.Resume(t), t += rnd(400);
                if (t % set == 0 && rnd(10)) {
                    const bool bad = rnd(100) < badPct;
                    o.Frame(0, bad), c.Frame(bad ? 60 : 10, bad);
                    c.GpuFrame(rnd(50));
                    if (bad && rnd(4) == 0) {
                        o.Dropped(), c.Dropped();
                    } else {
                        const int age = std::min(64, typical + (bad ? rnd(20) : 0));
                        o.Pair(age), c.Pair(age);
                    }
                }
                o.Update(t, 1e9 / 90, held, false), c.Update(t, 1e9 / 90, held, run & 1);
                checked++;
                differ += o.N() != c.N() || o.D() != c.D() || c.N() != set;
                changes += lastD && o.D() != lastD;
                lastD = o.D();
            }
        }
    printf("    %lld headset frames, %lld image age changes\n", (long long)checked, (long long)changes);
    Check(differ == 0 && changes > 100, "identical to the old controller at every headset frame");
}

} // namespace

int main(int argc, char** argv)
{
    const bool v = argc > 1 && !strcmp(argv[1], "-v");
    Both b;
    auto steady = [](double gpu, double cpu) {
        return [=](double, int f) { return Work{cpu + Noise(f, 1), gpu + 0.7 * Noise(f, 2)}; };
    };
    // hitches: a long frame about every 4 s, every third one followed by a few slow frames
    auto hitches = [](double gpu, double cpu) {
        return [=](double t, int f) {
            Work w{cpu + Noise(f, 1), gpu + 0.7 * Noise(f, 2)};
            const double p = std::fmod(t, 4.0);
            if (t > 1 && p < 0.02) w.cpu = 110;
            if (t > 1 && std::fmod(t, 12.0) < 0.2 && p >= 0.02) w.cpu = 28;
            return w;
        };
    };

    b = Compare({"steady GPU 19 ms, a 110 ms hitch every 4 s", 120, hitches(19, 12)}, v);
    Check(b.n.finalN == 2 && b.n.maxN == 2, "new: 45 fps all the time");
    b = Compare({"the same, GPU not measured", 120, hitches(19, 12), 90, true, false}, v);
    Check(b.n.finalN == 2 && b.n.maxN == 2, "new: 45 fps all the time");
    b = Compare({"the same, without spacewarp", 120, hitches(19, 12), 90, false}, v);
    Check(b.n.atN[2] >= b.o.atN[2] && b.n.maxN <= 3, "new: not longer at a lower rate than old, never below 30 fps");

    b = Compare({"steady GPU 24 ms", 120, steady(24, 12)}, v);
    Check(b.n.maxN == 3 && b.n.finalN == 3 && b.n.steps.size() <= 4, "new: 30 fps, no tries of 45 (they cannot hold)");
    b = Compare({"steady GPU 24 ms, not measured", 300, steady(24, 12), 90, true, false}, v);
    Check(b.n.maxN == 3 && b.n.atN[3] > 0.8, "new: 30 fps, tries of 45 get rarer");
    b = Compare({"steady GPU 24 ms, without spacewarp", 120, steady(24, 12), 90, false}, v);
    Check(b.n.maxN == 3 && b.n.finalN == 3, "new: 30 fps");

    b = Compare({"steady GPU 36 ms", 120, steady(36, 14)}, v);
    Check(b.n.finalN == 4 && b.n.maxN == 4, "new: 22.5 fps (the load really is over 33 ms)");
    b = Compare({"steady GPU 36 ms, not measured", 120, steady(36, 14), 90, true, false}, v);
    Check(b.n.maxN == 4 && b.n.atN[4] > 0.4, "new: 22.5 fps most of the time");
    b = Compare({"steady GPU 36 ms, without spacewarp", 120, steady(36, 14), 90, false}, v);
    Check(b.n.finalN == 4 && b.n.maxN == 4, "new: 22.5 fps");
    b = Compare({"CPU bound: 36 ms per frame", 60, steady(15, 36), 90, true, false}, v);
    Check(b.n.finalN == 4, "new: 22.5 fps");

    auto alternating = [](double lo, double hi, double s) {
        return [=](double t, int f) {
            return Work{12 + Noise(f, 1), (std::fmod(t, 2 * s) < s ? lo : hi) + 0.5 * Noise(f, 2)};
        };
    };
    b = Compare({"GPU alternating 21 / 23 ms every 5 s", 240, alternating(21, 23, 5)}, v);
    Check(b.n.steps.size() <= 5, "new: no oscillation (at most 4 changes in 4 min)");
    b = Compare({"GPU alternating 19 / 25 ms every 5 s", 240, alternating(19, 25, 5)}, v);
    Check(b.n.steps.size() <= b.o.steps.size() && b.n.steps.size() <= 10 && b.n.maxN <= 3, "new: few changes, never below 30 fps");
    b = Compare({"GPU alternating 19 / 25 ms every 20 s", 480, alternating(19, 25, 20)}, v);
    Check(b.n.maxN <= 3, "new: never below 30 fps");
    b = Compare({"GPU alternating 21 / 23 ms every 5 s, without spacewarp", 240, alternating(21, 23, 5), 90, false}, v);
    Check(b.n.steps.size() <= b.o.steps.size() && b.n.maxN <= 3, "new: not more changes than old");

    // run14 19:17:12: menu closed with the game at 30 fps: 1.3 s in VR (GPU 26.8 ms, 2 late frames of
    // 27), the menu once more for 2 s, then VR with GPU 19.5-20.6 ms, again 2 late frames at the start
    b = Compare({"run14: menu closed at 30 s, loading hitches, then GPU 20 ms", 90,
                 [](double t, int f) {
                     Work w{12 + Noise(f, 1), 20 + 0.7 * Noise(f, 2)};
                     if (t < 28) w.gpu = 25;
                     else if (t < 30) w.cpu = -2000;
                     else if (t < 31.3) w.gpu = 26.8, w.cpu = f % 14 == 0 ? 85 : 13;
                     else if (t < 33.3) w.cpu = -2000;
                     else if (t < 36) w.cpu = f % 14 == 0 ? 85 : 13;
                     return w;
                 }}, v);
    Check(b.n.maxN == 3 && b.n.finalN == 2, "new: stays at 30 fps through the hitches, then 45");
    Check(b.o.maxN > 3, "old: fell below 30 fps (as in the log)");

    // run16 / run17 start: first seconds of VR with 20-40% of slots late, then GPU 18 ms
    b = Compare({"VR start: 5 s of GPU 23 ms and slow frames, then 18 ms", 60,
                 [](double t, int f) {
                     Work w{12 + Noise(f, 1), 18 + 0.7 * Noise(f, 2)};
                     if (t < 5) w.gpu = 23, w.cpu = Noise(f, 3) > 0.5 ? 30 : 14;
                     return w;
                 }}, v);
    Check(b.n.finalN == 2 && b.n.atN[2] >= b.o.atN[2], "new: 45 fps, not later than old");

    // run17 19:19:16: 45 fps at GPU 18 ms left because of 2 late frames and 2-3 very late pairs of 89
    b = Compare({"run17: GPU 18 ms, two 60 ms frames in a row every 30 s", 150,
                 [](double t, int f) {
                     Work w{9 + Noise(f, 1), 18 + 0.7 * Noise(f, 2)};
                     if (t > 5 && std::fmod(t, 30.0) < 0.08) w.gpu = 60;
                     return w;
                 }}, v);
    Check(b.n.maxN == 2, "new: 45 fps all the time");

    b = Compare({"load falls from 36 to 18 ms at 40 s", 90,
                 [](double t, int f) { return Work{12 + Noise(f, 1), (t < 40 ? 36 : 18) + 0.7 * Noise(f, 2)}; }}, v);
    double back = 1e9;
    for (auto& s : b.n.steps)
        if (s.first > 40 && s.second == 2) back = std::min(back, s.first);
    Check(back < 60, "new: back at 45 fps within 20 s");

    b = Compare({"72 Hz, GPU 24 ms", 60, steady(24, 12), 72}, v);
    Check(b.n.finalN == 2, "new: 36 fps");
    b = Compare({"120 Hz, GPU 22 ms", 60, steady(22, 12), 120}, v);
    Check(b.n.finalN == 3, "new: 40 fps");
    b = Compare({"90 Hz, GPU 9 ms", 60, steady(9, 7)}, v);
    Check(b.n.maxN == 1, "new: 90 fps");

    // not hitches: long frames all the time
    auto every = [](int k, double ms, double typical) {
        return [=](double, int f) { return Work{(f % k == 0 ? ms : typical) + 0.5 * Noise(f, 1), 7}; };
    };
    b = Compare({"every 3rd frame 25 ms, the others 8 ms", 120, every(3, 25, 8), 90, false}, v);
    Check(b.n.atN[1] < 0.1 && b.n.maxN <= 3, "new: does not stay at 90 fps");
    b = Compare({"every 4th frame 15 ms, the others 5 ms", 120,
                 [](double, int f) { return Work{f % 4 ? 5.0 : 15.0, 4}; }, 144, true, false}, v);
    Check(b.n.atN[1] < 0.15, "new: does not stay at 144 fps");
    b = Compare({"every 3rd frame 50 ms, the others 12 ms", 120, every(3, 50, 12), 90, false}, v);
    Check(b.n.atN[2] < 0.1, "new: does not stay at 45 fps");
    b = Compare({"every 5th frame 40 ms, the others 25 ms", 120, every(5, 40, 25), 90, false, false}, v);
    Check(b.n.maxN == 3, "new: never below 30 fps (28 ms per frame on average)");
    b = Compare({"every 5th frame 30 ms, the others 24 ms", 120, every(5, 30, 24), 72, false, false}, v);
    Check(b.n.maxN == 2, "new: 36 fps (25 ms per frame on average)");
    b = Compare({"GPU 30 ms for 20 s, then 15 ms with three 40 ms frames every 3 s", 120,
                 [](double t, int f) {
                     return Work{t > 20 && std::fmod(t, 3.0) < 0.1 ? 40.0 : 10.0, (t < 20 ? 30 : 15) + Noise(f, 2)};
                 }}, v);
    Check(b.n.finalN == 2 && b.n.atN[2] > 0.7, "new: 45 fps soon after the load fell");
    b = Compare({"45 fps, 6 s of GPU 27 ms at 60 s", 120,
                 [](double t, int f) { return Work{10, (t > 60 && t < 66 ? 27 : 17) + Noise(f, 2)}; }, 90, true, false}, v);
    Check(b.n.finalN == 2 && b.n.fps > b.o.fps - 0.5, "new: back at 45 fps as fast as old");

    b = Compare({"every 5th frame 36 ms, the others 29.5 ms", 120, every(5, 36, 29.5), 90, false}, v);
    Check(b.n.maxN == 3, "new: never below 30 fps (31 ms per frame on average)");
    for (int k = 0; k < 4; k++) {
        b = Compare({"CPU 45 ms for 20 s, then every 5th frame 40 ms, the others 25 ms", 120,
                     [](double t, int f) { return Work{t < 20 || f % 5 == 0 ? (t < 20 ? 45.0 : 40.0) : 25.0, 7}; }, 90,
                     (k & 1) != 0, (k & 2) != 0}, v);
        Check(b.n.maxN >= 4 && b.n.finalN == 3, "new: below 30 fps, then back at 30");
    }
    b = Compare({"GPU alternating 28 / 46 ms every 6 s", 300, alternating(28, 46, 6)}, v);
    Check(b.n.steps.size() <= b.o.steps.size(), "new: not more changes than old");
    b = Compare({"GPU 15 and 45 ms in turn", 120, [](double, int f) { return Work{10, f & 1 ? 45.0 : 15.0}; }, 72}, v);
    Check(b.n.maxN == 2, "new: 36 fps (30 ms per frame on average)");
    b = Compare({"CPU 40 ms", 60, steady(10, 40), 144, true, false}, v);
    Check(b.n.finalN == 6, "new: 24 fps");
    b = Compare({"GPU 36 ms for 300 s, then 20 ms", 450,
                 [](double t, int f) { return Work{10, (t < 300 ? 36 : 20) + 0.5 * Noise(f, 2)}; }, 90, true, false}, v);
    double to30 = 1e9;
    for (auto& s : b.n.steps)
        if (s.first > 300 && s.second <= 3) to30 = std::min(to30, s.first);
    Check(to30 < 375, "new: back at 30 fps within 75 s");

    // a try must always end: no steady load may leave many slots late at a rate slower ones would hold
    // (but for 28-33 ms at 72 and 144 Hz: the rate is 36 fps then, the next one would be below 30)
    int stuck = 0, loads = 0;
    for (double hz : {72.0, 90.0, 120.0, 144.0})
        for (double gpu = 8; gpu <= 33; gpu += 1)
            for (int k = 0; k < 4; k++) {
                Scenario sc{"", 120, steady(gpu, 7), hz, (k & 1) != 0, (k & 2) != 0};
                sc.countFrom = 80;
                const Result r = Run<NewController>(sc, -1);
                loads++;
                const double floorSlot = 1000 / hz * std::floor(hz / 30 + 0.05);
                if (r.lateShare > 0.35 && gpu < floorSlot) {
                    stuck++;
                    printf("    %.0f Hz, GPU %.0f ms, spacewarp %d, measured %d: %.0f%% late at N %d\n", hz, gpu, k & 1, k >> 1,
                           100 * r.lateShare, r.finalN);
                }
            }
    printf("\n%d steady loads (8-33 ms, 72-144 Hz): slots late after 80 s\n", loads);
    Check(stuck == 0, "new: none over 35%");

    LogWindows();
    FixedIsUnchanged();
    printf("\n%s\n", g_failed ? "CHECKS FAILED" : "all checks passed");
    return g_failed ? 1 : 0;
}
