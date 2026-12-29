// Tests for streamed WavPack playback (DunneCore/Sampler/SampleStream). See build.sh.
//   stream-test exact  FILE.sfz LAYER       streamed output must equal decoded output, bit for bit
//   stream-test live   FILE.sfz [HOGS]      64 notes on a realtime thread, with HOGS busy threads
//   stream-test starve FILE.sfz             outrun the decoder: must fade without clicks and recover
//   stream-test fuzz   FILE.sfz SECONDS     random notes and sampler swaps (use with sanitizers)
#include "CoreSampler.h"
#include "SampleStream.h"
#include "wavpack.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mutex>
#include <pthread.h>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>
typedef CoreSampler *CoreSamplerRef;
#include "loaders_extracted.inc" // the real loaders, lifted from SamplerDSP.mm by build.sh

using DunneCore::SampleStreamer;
static const int kBlock = CORESAMPLER_CHUNKSIZE;

struct Region { std::string path; SampleDescriptor d; };

static std::vector<Region> parse(const std::string& sfz) {
    std::vector<Region> out; std::ifstream in(sfz); std::string line, def;
    std::string dir = sfz.substr(0, sfz.rfind('/') + 1);
    int lo = 0, hi = 127, key = 60, lov = 0, hiv = 127;
    while (std::getline(in, line)) {
        while (!line.empty() && isspace((unsigned char)line.back())) line.pop_back();
        if (line.rfind("default_path=", 0) == 0) def = line.substr(13);
        bool region = line.rfind("<region>", 0) == 0;
        if (!region && line.rfind("<group>", 0) != 0) continue;
        std::istringstream ss(line); std::string w, s;
        while (ss >> w) {
            size_t e = w.find('='); if (e == std::string::npos) continue;
            std::string k = w.substr(0, e), v = w.substr(e + 1);
            if (k == "lokey") lo = stoi(v); else if (k == "hikey") hi = stoi(v);
            else if (k == "pitch_keycenter") key = stoi(v); else if (k == "lovel") lov = stoi(v);
            else if (k == "hivel") hiv = stoi(v); else if (k == "sample") s = v;
        }
        if (!region) continue;
        Region r; r.path = dir + def + s; r.d = SampleDescriptor();
        r.d.noteNumber = key; r.d.noteFrequency = float(440.0 * pow(2.0, (key - 69.0) / 12.0));
        r.d.minimumNoteNumber = lo; r.d.maximumNoteNumber = hi;
        r.d.minimumVelocity = lov; r.d.maximumVelocity = hiv; out.push_back(r);
    }
    if (out.empty()) { fprintf(stderr, "no regions in %s\n", sfz.c_str()); exit(2); }
    return out;
}

static std::unique_ptr<CoreSampler> make(const std::vector<Region>& rs, bool streamed) {
    std::unique_ptr<CoreSampler> s(new CoreSampler());
    for (const Region& r : rs) {
        SampleFileDescriptor f = { r.d, r.path.c_str() };
        if (streamed) akCoreSamplerLoadStreamedCompressedFile(s.get(), &f);
        else akCoreSamplerLoadCachedCompressedFile(s.get(), &f);
    }
    s->buildKeyMap(); s->init(48000);
    s->setADSRAttackDurationSeconds(0); s->setADSRSustainFraction(1); s->setADSRReleaseDurationSeconds(0.2f);
    return s;
}

struct Block { float l[kBlock], r[kBlock];
    void render(CoreSampler& s) { memset(this, 0, sizeof *this); float *o[2] = { l, r }; s.render(2, kBlock, o); } };

static int exact(const std::string& sfz, int layer) {
    std::vector<Region> rs; std::string tag = "v" + std::to_string(layer) + ".wv";
    for (auto& r : parse(sfz)) if (r.path.size() > tag.size() && isdigit(r.path[r.path.size() - tag.size() - 1])
                                   && r.path.compare(r.path.size() - tag.size(), tag.size(), tag) == 0) rs.push_back(r);
    if (rs.empty()) { fprintf(stderr, "no layer %d\n", layer); return 2; }
    SampleStreamer::offline = true;
    auto a = make(rs, false), b = make(rs, true);
    Block x, y; long blocks = 0; double energy = 0;
    auto step = [&]() -> bool {
        x.render(*a); y.render(*b); blocks++;
        for (float f : x.l) energy += f * f;
        if (!memcmp(&x, &y, sizeof x)) return true;
        printf("layer %d: MISMATCH at block %ld\n", layer, blocks); return false;
    };
    int vel = std::max(1, rs[0].d.minimumVelocity);
    // Every key, held until its sample runs out.
    for (int half = 0; half < 2; half++) {
        for (int k = 21 + half; k <= 108; k += 2) { a->playNote(k, vel); b->playNote(k, vel); }
        for (int i = 0; i < 29 * 48000 / kBlock; i++) if (!step()) return 1;
    }
    // Random playing: retriggers, releases, pedal, pitch bend, filter.
    std::mt19937 g(layer);
    for (int i = 0; i < 12 * 48000 / kBlock; i++) {
        int e = g() % 400, k = 21 + g() % 88;
        if (e < 5) { a->playNote(k, vel); b->playNote(k, vel); }
        else if (e < 9) { a->stopNote(k, false); b->stopNote(k, false); }
        else if (e == 9) { bool d = g() & 1; a->sustainPedal(d); b->sustainPedal(d); }
        else if (e == 10) a->pitchOffset = b->pitchOffset = (int)(g() % 9) - 4;
        else if (e == 11) a->isFilterEnabled = b->isFilterEnabled = g() & 1;
        if (!step()) return 1;
    }
    if (energy < 1e-3) { printf("layer %d: silent, test is broken\n", layer); return 1; }
    printf("layer %2d: identical, %.0f s\n", layer, blocks * kBlock / 48000.0); return 0;
}

static double tick() { mach_timebase_info_data_t t; mach_timebase_info(&t); return 1e-9 * t.numer / t.denom; }

static int live(const std::string& sfz, int hogs) {
    auto s = make(parse(sfz), true);
    task_vm_info_data_t vm; mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vm, &n);
    std::atomic<bool> stop{false}; std::vector<std::thread> hs;
    for (int i = 0; i < hogs; i++) hs.emplace_back([&] {
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0); volatile double z = 1; while (!stop) z = z * 1.0000001; });
    const int q = 256, calls = 12 * 48000 / q; std::vector<double> t(calls); int missed = 0; double ts = tick();
    uint32_t u0 = SampleStreamer::underrunCount;
    std::thread th([&] {
        uint64_t period = uint64_t(q / 48000.0 / ts);
        thread_time_constraint_policy_data_t p = { (uint32_t)period, (uint32_t)(period / 2), (uint32_t)period, 1 };
        thread_policy_set(pthread_mach_thread_np(pthread_self()), THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&p, THREAD_TIME_CONSTRAINT_POLICY_COUNT);
        uint64_t next = mach_absolute_time() + period; Block b;
        for (int c = 0; c < calls; c++) {
            mach_wait_until(next); uint64_t a = mach_absolute_time();
            if (c % (2 * 48000 / q) == 0) // every 2 s, 64 notes in one callback, loudest layer
                for (int i = 0; i < 64; i++) s->playNote(21 + (i * 37) % 88, 127);
            for (int i = 0; i < q / kBlock; i++) b.render(*s);
            uint64_t e = mach_absolute_time(); t[c] = (e - a) * ts; next += period;
            if (e > next) { missed++; next = e + period; }
        }
    });
    th.join(); stop = true; for (auto& h : hs) h.join();
    uint32_t u = SampleStreamer::underrunCount - u0;
    double sum = 0; for (double v : t) sum += v; std::sort(t.begin(), t.end()); double b = q / 48000.0;
    printf("live, 64 notes, %d busy threads: footprint %.0f MB, callback mean %.1f%% p99 %.1f%% max %.1f%%, missed %d, underruns %u\n",
           hogs, vm.phys_footprint / 1e6, 100 * sum / calls / b, 100 * t[calls * 99 / 100] / b, 100 * t.back() / b, missed, u);
    return u || missed;
}

static int starve(const std::string& sfz) {
    std::vector<Region> one;
    for (auto& r : parse(sfz)) if (r.d.noteNumber == 60) one.push_back(r);
    auto run = [&](bool offline, float *maxStep, long *blocks) {
        SampleStreamer::offline = offline; auto s = make(one, true); s->playNote(60, 127);
        Block b; float prev = 0; *maxStep = 0; int quiet = 0;
        for (*blocks = 0; quiet < 48000 / kBlock && *blocks < 60 * 48000 / kBlock; ++*blocks) {
            b.render(*s); float e = 0;
            for (float f : b.l) { *maxStep = std::max(*maxStep, fabsf(f - prev)); prev = f; e = std::max(e, fabsf(f)); if (!std::isfinite(f)) return false; }
            quiet = s->voicePlayingNote(60) ? 0 : quiet + 1;
            // no pacing at all when !offline, apart from a pause now and then to let data arrive
            if (!offline && *blocks % 1500 == 0) usleep(500);
        }
        return s->voicePlayingNote(60) == nullptr;
    };
    float ref, got; long n0, n1;
    bool ok = run(true, &ref, &n0); uint32_t u0 = SampleStreamer::underrunCount;
    ok = run(false, &got, &n1) && ok; uint32_t u = SampleStreamer::underrunCount - u0;
    printf("starve: %u underruns, largest step %.4f (unstarved %.4f), %.1f s vs %.1f s, note finished: %s\n",
           u, got, ref, n1 * kBlock / 48000.0, n0 * kBlock / 48000.0, ok ? "yes" : "NO");
    return !(ok && u > 0 && got <= ref * 1.05f);
}

static int fuzz(const std::string& sfz, int seconds) {
    auto rs = parse(sfz); std::mt19937 g(1); long blocks = 0, swaps = 0; Block b;
    auto s = make(rs, true); uint64_t t0 = mach_absolute_time(); double ts = tick();
    while ((mach_absolute_time() - t0) * ts < seconds) {
        int e = g() % 300, k = 21 + g() % 88;
        if (e < 30) s->playNote(k, 1 + g() % 127); else if (e < 50) s->stopNote(k, g() & 1);
        else if (e == 50) s->sustainPedal(g() & 1);
        else if (e == 51 && g() % 20 == 0) { s = make(rs, true); swaps++; } // destroyed mid-note
        else if (e == 52) usleep(g() % 3000);
        b.render(*s); blocks++;
        for (float f : b.l) if (!std::isfinite(f)) { printf("fuzz: bad output\n"); return 1; }
    }
    printf("fuzz: %ld blocks, %ld swaps, %u underruns\n", blocks, swaps, SampleStreamer::underrunCount.load()); return 0;
}

int main(int c, char **v) {
    std::string m = c > 2 ? v[1] : ""; int n = c > 3 ? atoi(v[3]) : 0;
    if (m == "exact") return exact(v[2], n);
    if (m == "live") return live(v[2], n);
    if (m == "starve") return starve(v[2]);
    if (m == "fuzz") return fuzz(v[2], n);
    fprintf(stderr, "usage: stream-test exact|live|starve|fuzz FILE.sfz [N]\n"); return 2;
}
