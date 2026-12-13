#pragma once
// LOCAL (LEONIDA_AMBIENT_PASS, docs/rx580/AMBIENT_PASS.md). Included by d3d12_vulkan_device.cpp after DeviceState and
// before PipelineState.
//
// A stand-in for the indirect light the title's rays would give: right after a dispatch of a program that resolves
// light into an image, replay records one more dispatch, of a program built by tools/ambient_pass.py, that covers
// every pixel of that image with a constant. The helper program reads its descriptors from the same tables as the
// title's program (same user data, same layout), so nothing is decoded on the host; the host only reads the words
// of a few descriptors to log what they are.
//
//   LEONIDA_AMBIENT_PASS=<file>             the translated helper program (SPIR-V); unset: off
//   LEONIDA_AMBIENT_PASS_PROGRAMS=<parts>   library program names the pass follows, comma separated; a name holding any
//                                           part matches (the names are the title's: environment, not repository)
//   LEONIDA_AMBIENT_PASS_GRID=<gx>x<gy>     thread groups of the helper (8x4 threads each); default 320x360. The
//                                           helper bounds its writes by the image size, so a larger grid is only waste
//   LEONIDA_AMBIENT_PASS_OFFSETS=<bytes>    table offsets of descriptors to log; the LAST one is the image the pass writes,
//                                           read back (a 4x4 grid) after the first runs
//   LEONIDA_AMBIENT_PASS_LEVEL=<x>          the level (default 0.15): the floor the pass raises the light image to, per
//                                           channel (its own light stays where it is above). The level times the tint is
//                                           pushed as floats in user SGPRs s29..s31 (the ceiling in s28), so a new level needs no rebuild
//   LEONIDA_AMBIENT_PASS_LEVEL_FILE=<file>  re-read about every 2 s: one number, the new level (a bad file keeps the
//                                           old one); with it, captures are also written as lvl<thousandths>_NNN.ppm
//   LEONIDA_AMBIENT_PASS_MASK_OFFSET=<b>   offset in the title's first table of its mask image (the pass reads it itself;
//                                           the host reads it for the census of what the pass did)
//   LEONIDA_AMBIENT_PASS_CEILING=<x>        a texel above this is garbage, not light, and becomes the level (default 1000)
//   LEONIDA_AMBIENT_PASS_TINT=<r,g,b>       the level's tint (default 1,0.98,0.94)
class AmbientPass {
public:
    static AmbientPass* get() {
        static AmbientPass* instance = []() -> AmbientPass* {
            const char* file = std::getenv("LEONIDA_AMBIENT_PASS");
            if (!file || !*file) return nullptr;
            auto* p = new AmbientPass();  // never destroyed: build threads outlive the device
            if (!p->setup(file)) {
                delete p;
                return nullptr;
            }
            return p;
        }();
        return instance;
    }

    bool wants(const std::string& name) const {
        for (const std::string& part : parts_)
            if (name.find(part) != std::string::npos) return true;
        return false;
    }

    const std::vector<std::uint32_t>& words() const { return words_; }
    std::uint32_t groups_x() const { return gx_; }
    std::uint32_t groups_y() const { return gy_; }
    const std::vector<std::uint64_t>& offsets() const { return offsets_; }
    // LEONIDA_AMBIENT_PASS_PROBE=<table>:<offset>,...: descriptors to describe in the log (table 0 or 1 of the title's
    // two): their words, size and the format of the image behind them. To find which one is the depth image.
    const std::vector<std::pair<unsigned, std::uint64_t>>& probe() const { return probe_; }
    // The probe entry that holds the depth image (an index into probe(), -1: not found yet). Found by the host: the
    // first of them whose image has a depth format and the light image's size. The creases need it: until then
    // their strength is 0.
    int depth_slot() const { return depth_slot_.load(std::memory_order_relaxed); }
    void set_depth_slot(int slot) {
        depth_slot_.store(slot, std::memory_order_relaxed);
        apply();
    }
    // The offset in the title's FIRST table (user dword 4) of its mask image: where it is zero the title skips the pixel.
    // LEONIDA_AMBIENT_PASS_MASK_OFFSET; ~0: not named (no census).
    std::uint64_t mask_offset() const { return mask_offset_; }
    double ceiling() const { return ceiling_; }
    void level_floats(float out[3]) const {
        for (int i = 0; i < 3; ++i) {
            const std::uint32_t b = level_bits_[5 + i].load(std::memory_order_relaxed);
            std::memcpy(&out[i], &b, 4);
        }
    }

    // The current level times the tint, as three floats (their bits): pushed to the helper as s29..s31 with each
    // dispatch. The pass raises the texels of the light image to at least this.
    const std::atomic<std::uint32_t>* words_source() const { return level_bits_; }  // s24..s31: near, tan_y, crease strength, crease radius, ceiling, level r, g, b
    std::uint32_t word() const {  // the packed texel of the level, for the log
        return rt::ambient::e5_pack(level_ * tint_[0], level_ * tint_[1], level_ * tint_[2]);
    }
    // Re-reads the level file when about 2 s have passed (any thread; one reads).
    void poll() {
        if (level_file_.empty()) return;
        const std::int64_t now = rt::capture_trigger::now_ms();
        std::int64_t due = next_poll_ms_.load(std::memory_order_relaxed);
        if (now < due || !next_poll_ms_.compare_exchange_strong(due, now + (pair_state_ ? 100 : 2000))) return;
        // A change is made between two captures of the same view (capture_trigger.h): ask for the frame, apply when it
        // is written (or after 3 s), let the pipeline settle a moment, ask for the second.
        if (pair_state_ == 1) {
            if (rt::capture_trigger::g_pair_request.load() == 2 || now - pair_since_ > 3000) {
                apply_change(pair_level_, pair_crease_);
                pair_state_ = 2;
                pair_since_ = now;
            }
            return;
        }
        if (pair_state_ == 2) {
            if (now - pair_since_ > 400) {
                rt::capture_trigger::g_pair_request.store(3);
                pair_state_ = 3;
                pair_since_ = now;
            }
            return;
        }
        if (pair_state_ == 3) {
            if (rt::capture_trigger::g_pair_request.load() == 0 || now - pair_since_ > 3000) {
                rt::capture_trigger::g_pair_request.store(0);
                pair_state_ = 0;
            }
            return;
        }
        std::ifstream in(level_file_);
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        double level = level_, crease = crease_mult_;
        if (!in || !rt::ambient::parse_level_file(text, level, crease) ||
            (file_seen_ && level == level_ && crease == crease_mult_)) return;
        if (file_seen_ && rt::capture_trigger::g_level_milli.load() > 0) {  // after the first: between two captures
            pair_level_ = level;
            pair_crease_ = crease;
            pair_state_ = 1;
            pair_since_ = now;
            rt::capture_trigger::g_pair_serial.fetch_add(1);
            rt::capture_trigger::g_pair_request.store(1);
            return;
        }
        file_seen_ = true;
        apply_change(level, crease);
    }

    void apply_change(double level, double crease) {
        level_ = level;
        crease_mult_ = crease;
        apply();
        // From the first good read the captures carry the level in their names (capture_trigger.h): thousandths of
        // it, plus 10000 while the creases are on.
        rt::capture_trigger::g_level_milli.store(int(level_ * 1000.0 + 0.5) + (crease_mult_ > 0 ? 10000 : 0));
        std::fprintf(stderr, "[ambient] level is now %g, creases x%g (packed word %08x)\n", level_, crease_mult_, word());
    }

    // Per program state: 0 not built, 1 building, 2 ready, 3 failed.
    struct State {
        std::atomic<int> state{0};
        std::atomic<VkPipeline> pipeline{VK_NULL_HANDLE};
        std::atomic<std::uint64_t> runs{0};
        // The read-back of a 4x4 grid of texels of the image the pass wrote: a small host-visible buffer of two slots of
        // 256 bytes (0: right after the pass, 1: at the start of the next dispatch, after the title's own program wrote
        // again), each logged by a thread once the submission that holds the copy has completed (its retire ticket).
        VkBuffer readback = VK_NULL_HANDLE;
        VkDeviceMemory readback_memory = VK_NULL_HANDLE;
        std::uint8_t* readback_map = nullptr;
        bool readback_failed = false;
        std::atomic<bool> readback_busy[2] = {false, false};
        std::atomic<std::uint32_t> readback_count{0};
        std::atomic<bool> want_next{false};
        // The census: a dense grid of sample points read back before and after the pass (and the title's mask there), to
        // count what the pass did (see ambient_record_census).
        VkBuffer census = VK_NULL_HANDLE;
        VkDeviceMemory census_memory = VK_NULL_HANDLE;
        std::uint8_t* census_map = nullptr;
        bool census_failed = false;
        std::atomic<bool> census_busy{false};
        bool census_armed = false;  // the pre-pass copy of this run was recorded: record the post-pass one
        std::atomic<std::uint32_t> census_count{0};
        VkImage census_light = VK_NULL_HANDLE;
        std::uint32_t census_w = 0, census_h = 0;  // a slot-0 copy was taken: take slot 1 at the next dispatch
    };

private:
    static std::vector<std::string> split(const char* v) {
        std::vector<std::string> out;
        for (std::string t = v ? v : ""; !t.empty();) {
            const std::size_t c = t.find(',');
            if (c != 0) out.push_back(t.substr(0, c));
            if (c == std::string::npos) break;
            t.erase(0, c + 1);
        }
        return out;
    }

    bool setup(const char* file) {
        parts_ = split(std::getenv("LEONIDA_AMBIENT_PASS_PROGRAMS"));
        if (parts_.empty()) {
            std::fprintf(stderr, "[ambient] LEONIDA_AMBIENT_PASS_PROGRAMS names no program: the pass is off\n");
            return false;
        }
        for (const std::string& t : split(std::getenv("LEONIDA_AMBIENT_PASS_PROBE"))) {
            const std::size_t colon = t.find(':');
            if (colon == std::string::npos) continue;
            probe_.emplace_back(unsigned(std::strtoul(t.c_str(), nullptr, 0) ? 1 : 0), std::strtoull(t.c_str() + colon + 1, nullptr, 0));
        }
        for (const std::string& t : split(std::getenv("LEONIDA_AMBIENT_PASS_OFFSETS")))
            offsets_.push_back(std::strtoull(t.c_str(), nullptr, 0));
        if (const char* grid = std::getenv("LEONIDA_AMBIENT_PASS_GRID")) {
            unsigned x = 0, y = 0;
            if (std::sscanf(grid, "%ux%u", &x, &y) == 2 && x && y && x <= 4096 && y <= 4096) {
                gx_ = x;
                gy_ = y;
            } else {
                std::fprintf(stderr, "[ambient] LEONIDA_AMBIENT_PASS_GRID=%s is not <x>x<y>: using %ux%u\n", grid, gx_, gy_);
            }
        }
        if (const char* v = std::getenv("LEONIDA_AMBIENT_PASS_TINT"))
            if (!rt::ambient::parse_tint(v, tint_)) std::fprintf(stderr, "[ambient] LEONIDA_AMBIENT_PASS_TINT=%s is not r,g,b: default\n", v);
        if (const char* v = std::getenv("LEONIDA_AMBIENT_PASS_LEVEL"))
            if (!rt::ambient::parse_level(v, level_)) std::fprintf(stderr, "[ambient] LEONIDA_AMBIENT_PASS_LEVEL=%s is not a level: %g\n", v, level_);
        if (const char* v = std::getenv("LEONIDA_AMBIENT_PASS_LEVEL_FILE")) level_file_ = v;
        if (const char* v = std::getenv("LEONIDA_AMBIENT_PASS_MASK_OFFSET")) mask_offset_ = std::strtoull(v, nullptr, 0);
        if (const char* v = std::getenv("LEONIDA_AMBIENT_PASS_CREASE")) {
            double s = strength_, r = radius_;
            char comma = 0;
            if (std::sscanf(v, "%lf%c%lf", &s, &comma, &r) >= 1 && std::isfinite(s) && s >= 0 && std::isfinite(r) && r > 0) {
                strength_ = s;
                radius_ = r;
            } else {
                std::fprintf(stderr, "[ambient] LEONIDA_AMBIENT_PASS_CREASE=%s is not <strength>,<radius>: %g,%g\n", v, strength_, radius_);
            }
        }
        if (const char* v = std::getenv("LEONIDA_AMBIENT_PASS_NEAR")) near_ = std::strtod(v, nullptr) > 0 ? std::strtod(v, nullptr) : near_;
        if (const char* v = std::getenv("LEONIDA_AMBIENT_PASS_TAN_Y")) tan_y_ = std::strtod(v, nullptr) > 0 ? std::strtod(v, nullptr) : tan_y_;
        if (const char* v = std::getenv("LEONIDA_AMBIENT_PASS_CEILING"))
            if (!rt::ambient::parse_level(v, ceiling_)) std::fprintf(stderr, "[ambient] LEONIDA_AMBIENT_PASS_CEILING=%s is not a number: %g\n", v, ceiling_);
        apply();
        std::ifstream in(file, std::ios::binary);
        if (!in) {
            std::fprintf(stderr, "[ambient] cannot read %s: the pass is off\n", file);
            return false;
        }
        std::vector<char> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (bytes.size() < 20 || bytes.size() % 4) {
            std::fprintf(stderr, "[ambient] %s is not SPIR-V: the pass is off\n", file);
            return false;
        }
        words_.resize(bytes.size() / 4);
        std::memcpy(words_.data(), bytes.data(), bytes.size());
        if (words_[0] != 0x07230203u) {
            std::fprintf(stderr, "[ambient] %s is not SPIR-V (magic %08x): the pass is off\n", file, words_[0]);
            return false;
        }
        std::fprintf(stderr, "[ambient] pass on: %zu bytes of SPIR-V, %zu program part(s), %ux%u groups, level %g (word %08x)%s\n",
                     bytes.size(), parts_.size(), gx_, gy_, level_, word(), level_file_.empty() ? "" : ", level file on");
        return true;
    }

    void apply() {
        const double crease[4] = {near_, tan_y_, depth_slot_.load(std::memory_order_relaxed) >= 0 ? strength_ * crease_mult_ : 0.0, radius_};
        for (int i = 0; i < 4; ++i)
            level_bits_[i].store(rt::ambient::float_bits(float(crease[i])), std::memory_order_relaxed);
        level_bits_[4].store(rt::ambient::float_bits(float(ceiling_)), std::memory_order_relaxed);
        for (int i = 0; i < 3; ++i)
            level_bits_[5 + i].store(rt::ambient::float_bits(float(level_ * tint_[i])), std::memory_order_relaxed);
    }

    double level_ = 0.15, tint_[3] = {1.0, 0.98, 0.94};
    std::string level_file_;
    bool file_seen_ = false;
    std::atomic<std::uint32_t> level_bits_[8] = {};
    // The creases (a program made with a depth image reads them): the near plane and the tangent of half the field of
    // view the depth is read in, the strength, and the radius in metres. LEONIDA_AMBIENT_PASS_CREASE=<strength>,<radius>
    // (0 strength: none), _NEAR, _TAN_Y.
    std::atomic<int> depth_slot_{-1};
    double crease_mult_ = 1.0;
    int pair_state_ = 0;  // 0 idle, 1 waiting for the first capture, 2 settling, 3 waiting for the second
    std::int64_t pair_since_ = 0;
    double pair_level_ = 0, pair_crease_ = 0;  // the level file's second number
    double near_ = 0.1, tan_y_ = 0.45, strength_ = 1.0, radius_ = 0.6;
    double ceiling_ = 1000.0;
    std::uint64_t mask_offset_ = ~0ull;
    std::atomic<std::int64_t> next_poll_ms_{0};
    std::vector<std::string> parts_;
    std::vector<std::uint64_t> offsets_;
    std::vector<std::pair<unsigned, std::uint64_t>> probe_;
    std::vector<std::uint32_t> words_;
    std::uint32_t gx_ = 320, gy_ = 360;
};
