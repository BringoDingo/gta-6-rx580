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
//   LEONIDA_AMBIENT_PASS_LEVEL=<x>          the level (default 0.3); the pass writes the texel word of this level, made on
//                                           the host and pushed as user SGPR s31, so a new level needs no rebuild
//   LEONIDA_AMBIENT_PASS_LEVEL_FILE=<file>  re-read about every 2 s: one number, the new level (a bad file keeps the
//                                           old one); with it, captures are also written as lvl<thousandths>_NNN.ppm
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

    // The texel word of the current level: pushed to the helper as s31 with each dispatch.
    std::uint32_t word() const { return word_.load(std::memory_order_relaxed); }
    const std::atomic<std::uint32_t>* word_source() const { return &word_; }
    // Re-reads the level file when about 2 s have passed (any thread; one reads).
    void poll() {
        if (level_file_.empty()) return;
        const std::int64_t now = rt::capture_trigger::now_ms();
        std::int64_t due = next_poll_ms_.load(std::memory_order_relaxed);
        if (now < due || !next_poll_ms_.compare_exchange_strong(due, now + 2000)) return;
        std::ifstream in(level_file_);
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        double level = level_;
        if (!in || !rt::ambient::parse_level(text, level) || (file_seen_ && level == level_)) return;
        file_seen_ = true;
        level_ = level;
        apply();
        // From the first good read the captures carry the level in their names (capture_trigger.h).
        rt::capture_trigger::g_level_milli.store(int(level_ * 1000.0 + 0.5));
        std::fprintf(stderr, "[ambient] level is now %g (packed word %08x)\n", level_, word());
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
        std::atomic<bool> want_next{false};  // a slot-0 copy was taken: take slot 1 at the next dispatch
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
        word_.store(rt::ambient::e5_pack(level_ * tint_[0], level_ * tint_[1], level_ * tint_[2]), std::memory_order_relaxed);
    }

    double level_ = 0.3, tint_[3] = {1.0, 0.98, 0.94};
    std::string level_file_;
    bool file_seen_ = false;
    std::atomic<std::uint32_t> word_{0};
    std::atomic<std::int64_t> next_poll_ms_{0};
    std::vector<std::string> parts_;
    std::vector<std::uint64_t> offsets_;
    std::vector<std::uint32_t> words_;
    std::uint32_t gx_ = 320, gy_ = 360;
};
