#pragma once
// LOCAL DIAGNOSTIC (differential execution, docs/rx580/DIFF_EXEC.md). Included by d3d12_vulkan_device.cpp after
// DeviceState and before PipelineState; it uses both the device and replay's function table.
//
// LEONIDA_DIFF_PACK=<shader pack> names a second pack whose library compute modules are the "old" translation of the
// programs the main pack (LEONIDA_SHADERS) holds. At a sampled dispatch of a program that exists in both, replay
// records, on the title's own memory:
//   1. a snapshot P of the live part of the GPU address arena,
//   2. the old module's dispatch, and a snapshot O1 of the arena after it,
//   3. an undo (arena := P wherever they differ), the old module's dispatch again, and a pass that marks every dword
//      where the arena still equals O1 (the dwords the old module reproduces),
//   4. an undo, then the title's dispatch with the main pack's module (the memory ends as without the diagnostic), and
//      a pass that classifies, location by location, how the new result differs from O1 (src/diff_exec_verdict.h).
// The result lines are printed by a poller thread as the GPU finishes them.
//
// The old module is built from the old pack's own index entry (its binding use, code base, subgroup size), and a pair
// that cannot share one pipeline layout is reported "not-comparable". Both packs must use the same descriptor hash and
// table layout (the runtime picks one for the whole run), or the old module reads another set 0: setup refuses it.
//
// What it does not see: writes outside the compared window (the window ends at the smaller of the arena's high-water
// mark and LEONIDA_DIFF_WINDOW_MB; a job says when that cut something off, and then never reports "same"), writes into
// the descriptor heaps the CPU keeps rewriting (left out, and counted), and writes to title memory outside the arena.
// Writes the old module makes in those places are not undone, so they can reach its second run and the new module's.
// The undo copies the snapshot back over what the old module changed, so a dword the CPU writes there during the few
// milliseconds of a job can be lost: a diagnostic, not for play.
// The compare shader (src/diff_exec_spv.h) and the verdict (src/diff_exec_verdict.h) are included at the top of
// d3d12_vulkan_device.cpp: both declare namespace leonida, which must not nest inside this one.

class DiffExec {
public:
    static DiffExec* get(DeviceState& device) {
        static DiffExec* instance = [&device]() -> DiffExec* {
            char dir[MAX_PATH] = {};
            const DWORD n = GetEnvironmentVariableA("LEONIDA_DIFF_PACK", dir, sizeof(dir));
            if (!n || n >= sizeof(dir)) return nullptr;
            auto* d = new DiffExec(device, dir);  // never destroyed: the poller and the twin builds outlive the device
            if (!d->setup()) {
                std::fprintf(stderr, "[diff] could not set up differential execution; it is off\n");
                return nullptr;
            }
            return d;
        }();
        return instance;
    }

    // LEONIDA_DIFF_SWAP=<seconds>: no comparison jobs. Instead the title's dispatches of the programs the other pack
    // holds alternate between the two modules: that many seconds with the main pack's, then as many with the other
    // pack's, from LEONIDA_DIFF_AFTER on. For timing one module against another in one run (the GPU profile).
    bool swapping() const { return swap_ms_ != 0; }
    // Whether the other pack's modules are the ones to run now. Logs each change of turn once.
    bool other_turn() {
        const std::uint64_t now = GetTickCount64();
        if (!swap_ms_ || now < after_ms_ || !armed()) return false;
        const std::uint64_t turn = (now - after_ms_) / swap_ms_;
        if (turn_.exchange(turn) != turn)
            std::fprintf(stderr, "[diff] swap: turn %llu, %s modules from here (%llu s a turn)\n",
                         static_cast<unsigned long long>(turn), (turn & 1) ? "the other pack's" : "the main pack's",
                         static_cast<unsigned long long>(swap_ms_ / 1000));
        return (turn & 1) != 0;
    }

    // Is this library program a candidate at all.
    bool wants(const std::string& name) const {
        if (name.rfind("library/", 0) != 0) return false;
        if (only_.empty()) return true;
        for (const auto& part : only_)
            if (name.find(part) != std::string::npos) return true;
        return false;
    }

    // The old module of a program, with the old pack's own metadata. `problem` is empty when the pair can be compared.
    struct Twin {
        leonida::ShaderEntry entry;  // the old pack's entry
        std::vector<std::uint32_t> words;
        leonida::SubgroupRequest subgroup;
        std::string problem;
    };

    Twin make_twin(const leonida::ShaderEntry& main_entry, const leonida::ShaderLibrary* main_library) {
        Twin twin;
        const auto it = alt_by_name_.find(main_entry.name);
        if (it == alt_by_name_.end()) {
            twin.problem = "not in the old pack";
            return twin;
        }
        twin.entry = *it->second;
        const leonida::ShaderEntry& old = twin.entry;
        twin.words = alt_lib_.spirv(old);
        if (twin.words.empty()) {
            twin.problem = "the old module is missing or not SPIR-V";
            return twin;
        }
        if (main_library && main_library->spirv(main_entry) == twin.words) {
            twin.problem = "same module in both packs";
            return twin;
        }
        // The pipeline layout, the code base and the device features are the main entry's; the old module must fit them.
        if ((old.binding_count != 0) != (main_entry.binding_count != 0)) {
            twin.problem = "not comparable: the packs disagree on whether the module uses the bindless set";
            return twin;
        }
        if ((old.uses_code_base || !old.code_base_known) != (main_entry.uses_code_base || !main_entry.code_base_known)) {
            twin.problem = "not comparable: the packs disagree on whether the module reads its code base";
            return twin;
        }
        if (old.needs_maintenance8 && !dev_.info.maintenance8) {
            twin.problem = "not comparable: the old module needs VK_KHR_maintenance8";
            return twin;
        }
        twin.subgroup = leonida::decide_subgroup_size(old, dev_.info.subgroup);
        return twin;
    }

    void note_skip(const std::string& name, const char* why) {
        std::fprintf(stderr, "[diff] %s: %s\n", name.c_str(), why);
    }

    // Per-program sampling: a job at the first dispatch after the twin is built, then every `every_` dispatches, at
    // most `runs_` times, no sooner than LEONIDA_DIFF_AFTER seconds into the process and, with LEONIDA_DIFF_ARM, only
    // while that file exists.
    bool due(const std::atomic<unsigned>& jobs, const std::atomic<unsigned>& next_due, unsigned seen) {
        if (GetTickCount64() < after_ms_) return false;
        if (!armed()) return false;
        return jobs.load() < runs_ && seen >= next_due.load();
    }
    unsigned every() const { return every_; }

    // False until a job could run (after LEONIDA_DIFF_AFTER, and while LEONIDA_DIFF_ARM exists). Until then no twin is built:
    // a twin compile makes the title's submissions wait on the driver, and the load is slow enough already.
    bool active() {
        return GetTickCount64() >= after_ms_ && armed();
    }

    // LEONIDA_DIFF_ARM=<file>: jobs only run while that file exists (checked twice a second), so an outside watcher can
    // start them when the scene it cares about is on screen.
    bool armed() {
        if (arm_path_.empty()) return true;
        const std::uint64_t now = GetTickCount64();
        if (now - arm_checked_ms_.load() >= 500) {
            arm_checked_ms_.store(now);
            armed_.store(GetFileAttributesA(arm_path_.c_str()) != INVALID_FILE_ATTRIBUTES);
        }
        return armed_.load();
    }

    // Records one job. false: nothing was recorded (the title's dispatch is then recorded by replay as usual).
    bool record(VkCommandBuffer cb, const leonida::ReplayFunctions& vk, VkPipeline normal, VkPipeline old_pipeline,
                const std::function<void(VkPipeline)>& run, const std::string& name, unsigned occurrence, std::uint32_t x,
                std::uint32_t y, std::uint32_t z) {
        if (!vk.copy_buffer || !vk.fill_buffer || !vk.pipeline_barrier || !vk.bind_pipeline || !vk.push_constants ||
            !vk.dispatch)
            return false;
        const Window window = live_window();
        if (window.spans.empty()) {
            if (!empty_logged_.exchange(true))
                std::fprintf(stderr, "[diff] no job can run: the compared window (arena up to %llu MiB, cap %llu MiB) holds "
                                     "nothing outside the descriptor heaps; raise LEONIDA_DIFF_WINDOW_MB\n",
                             static_cast<unsigned long long>(window.window_end >> 20),
                             static_cast<unsigned long long>(cap_bytes_ >> 20));
            return false;
        }
        unsigned slot = 0;
        {
            std::lock_guard lock(jobs_mutex_);
            if (free_slots_.empty()) {
                if (!slots_logged_.exchange(true))
                    std::fprintf(stderr, "[diff] no free result slot (%u jobs wait for their results): sampling pauses "
                                         "until the GPU has finished some\n", kSlots);
                return false;
            }
            slot = free_slots_.back();
            free_slots_.pop_back();
            jobs_.push_back({slot, name, occurrence, x, y, z, window});
        }
        std::uint8_t* base = res_map_ + std::size_t(slot) * kSlotBytes;
        std::memset(base, 0, kSlotBytes);
        *reinterpret_cast<std::uint32_t*>(base + kHeader + offsetof(Result, first)) = 0xffffffffu;
        const VkBuffer arena = dev_.arena.buffer;
        const VkDeviceAddress arena_addr = dev_.arena.address;
        const VkDeviceAddress out_addr = res_addr_ + VkDeviceAddress(slot) * kSlotBytes + kHeader;
        const auto barrier = [&] {
            VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
            mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            vk.pipeline_barrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0,
                                nullptr, 0, nullptr);
        };
        const auto copy_out = [&](VkBuffer to) {
            std::vector<VkBufferCopy> regions;
            regions.reserve(window.spans.size());
            for (const auto& s : window.spans) regions.push_back({s.begin, s.begin, s.end - s.begin});
            vk.copy_buffer(cb, arena, to, std::uint32_t(regions.size()), regions.data());
        };
        struct Params {
            std::uint64_t a, b, c, s, out;
            std::uint32_t mode, first_dword, dwords;
        };
        const VkDeviceAddress p_addr = snap_addr_[0], o_addr = snap_addr_[1];
        const auto pass = [&](std::uint32_t mode) {
            vk.bind_pipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_);
            for (const auto& s : window.spans) {
                Params params{arena_addr, o_addr, p_addr, bits_addr_, out_addr, mode, std::uint32_t(s.begin / 4),
                              std::uint32_t((s.end - s.begin) / 4)};
                vk.push_constants(cb, layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(params), &params);
                const std::uint64_t groups = (std::uint64_t(params.dwords) + 255) / 256;
                vk.dispatch(cb, std::uint32_t(std::min<std::uint64_t>(groups, 65535)),
                            std::uint32_t((groups + 65534) / 65535), 1);
            }
        };
        barrier();
        vk.fill_buffer(cb, bits_buf_, 0, bits_bytes_, 0);   // the stability marks
        copy_out(snap_[0]);                                 // P
        barrier();
        run(old_pipeline);                                  // old
        barrier();
        copy_out(snap_[1]);                                 // O1
        barrier();
        pass(0);                                            // undo
        barrier();
        run(old_pipeline);                                  // old again
        barrier();
        pass(1);                                            // stability: where the second run equals the first
        barrier();
        pass(0);                                            // undo
        barrier();
        run(normal);                                        // the title's dispatch, the main pack's module
        barrier();
        pass(2);                                            // classify the new result against O1
        barrier();
        vk.fill_buffer(cb, res_buf_, VkDeviceSize(slot) * kSlotBytes, 4, kDone);
        // The poller reads the marker from the host: make the transfer write visible to it.
        VkMemoryBarrier host{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vk.pipeline_barrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &host, 0, nullptr, 0,
                            nullptr);
        return true;
    }

    ~DiffExec() {
        stop_.store(true);
        if (poller_.joinable()) poller_.join();
    }

private:
    static constexpr unsigned kSlots = 4096, kSlotBytes = 256, kHeader = 16;
    static constexpr std::uint32_t kDone = 0xd00df00du;
    struct Span {
        VkDeviceSize begin, end;
    };
    // One job's view of the arena.
    struct Window {
        std::vector<Span> spans;      // what is compared: the live part of the arena without the descriptor heaps
        VkDeviceSize live_end = 0;    // the arena's high-water mark, rounded up
        VkDeviceSize window_end = 0;  // where the compared range stops
        VkDeviceSize excluded = 0;    // bytes of descriptor heaps inside the range, left out
        bool truncated = false;       // live_end > window_end
        VkDeviceSize bytes() const {
            VkDeviceSize n = 0;
            for (const auto& s : spans) n += s.end - s.begin;
            return n;
        }
    };
    struct Job {
        unsigned slot;
        std::string name;
        unsigned occurrence;
        std::uint32_t x, y, z;
        Window window;
    };
    // The result block the compare pass fills (src/diff_exec.comp, `Result`).
    struct Result {
        std::uint32_t wrote, unstable, extra, missing, value, low8, first, pad0;
        std::uint32_t seen[3], pad1;
        std::uint32_t samples[36];  // [category: extra, missing, value][slot 4][dword index, new, old]
    };
    static_assert(sizeof(Result) + 16 <= kSlotBytes, "a job's result must fit its slot");

    DiffExec(DeviceState& device, std::string dir) : dev_(device), alt_dir_(std::move(dir)) {}

    static unsigned env_unsigned(const char* name, unsigned fallback) {
        char v[32] = {};
        const DWORD n = GetEnvironmentVariableA(name, v, sizeof(v));
        return n && n < sizeof(v) ? unsigned(std::strtoul(v, nullptr, 10)) : fallback;
    }

    bool setup() {
        auto& vk = dev_.context->vk;
        if (!dev_.arena.buffer || !dev_.arena.size || !vk.vkGetBufferDeviceAddress) return false;
        // The old pack, with its own entries. The descriptor hash and table layout must be the main pack's.
        std::string error;
        if (!alt_lib_.load(alt_dir_, &error)) {
            std::fprintf(stderr, "[diff] cannot read the old pack %s: %s\n", alt_dir_.string().c_str(), error.c_str());
            return false;
        }
        for (const leonida::ShaderEntry* e : alt_lib_.stage_entries("cs")) alt_by_name_.emplace(e->name, e);
        // The runtime has one descriptor hash and one table layout for the whole run (the main pack's vote, or the
        // LEONIDA_DESCRIPTOR_* overrides). An old module must probe with that hash, and may be a plain module under any
        // layout (it ignores the kind word) but not a tagged one under a plain table. The old pack's own census says which
        // kinds it holds; it need not equal the main pack's overall vote.
        if (const leonida::ShaderLibrary* main = dev_.library()) {
            leonida::DescriptorHashKind hash = main->descriptor_hash_kind();
            leonida::descriptor_hash_kind_from_env(std::getenv("LEONIDA_DESCRIPTOR_HASH"), &hash);
            leonida::DescriptorTableLayout table = main->descriptor_table_layout();
            leonida::descriptor_table_layout_from_env(std::getenv("LEONIDA_DESCRIPTOR_TABLE"), &table);
            const auto& old_hash = alt_lib_.descriptor_hash_census();
            const auto& old_table = alt_lib_.descriptor_table_census();
            const bool hash_ok = hash == leonida::DescriptorHashKind::fnv1a ? old_hash.fnv1a_fmix32 == 0 : old_hash.fnv1a == 0;
            const bool table_ok = table == leonida::DescriptorTableLayout::tagged || old_table.tagged == 0;
            if (!hash_ok || !table_ok) {
                std::fprintf(stderr, "[diff] the old pack has modules the runtime's descriptor setup (hash %s, table %s) "
                                     "cannot serve (%zu fnv1a_fmix32 / %zu fnv1a, %zu tagged / %zu plain): they would read "
                                     "another set 0. Translate both packs the same way.\n",
                             leonida::descriptor_hash_kind_name(hash), leonida::descriptor_table_layout_name(table),
                             old_hash.fnv1a_fmix32, old_hash.fnv1a, old_table.tagged, old_table.plain);
                return false;
            }
        }
        runs_ = env_unsigned("LEONIDA_DIFF_RUNS", 3);
        every_ = std::max(1u, env_unsigned("LEONIDA_DIFF_EVERY", 100));
        after_ms_ = GetTickCount64() + std::uint64_t(env_unsigned("LEONIDA_DIFF_AFTER", 0)) * 1000;
        char arm[MAX_PATH] = {};
        if (const DWORD n = GetEnvironmentVariableA("LEONIDA_DIFF_ARM", arm, sizeof(arm)); n && n < sizeof(arm))
            arm_path_ = arm;
        char only[512] = {};
        if (const DWORD n = GetEnvironmentVariableA("LEONIDA_DIFF_ONLY", only, sizeof(only)); n && n < sizeof(only)) {
            std::string text(only);
            for (std::size_t at = 0; at < text.size();) {
                const std::size_t end = std::min(text.find(',', at), text.size());
                if (end > at) only_.push_back(text.substr(at, end - at));
                at = end + 1;
            }
        }
        swap_ms_ = std::uint64_t(env_unsigned("LEONIDA_DIFF_SWAP", 0)) * 1000;
        if (swap_ms_) {  // swapping runs no job: no snapshot buffers, compare pass or poller
            std::fprintf(stderr, "[diff] swap: the main pack and %s take turns of %llu s; no comparison jobs\n",
                         alt_dir_.string().c_str(), static_cast<unsigned long long>(swap_ms_ / 1000));
            return true;
        }
        cap_bytes_ = VkDeviceSize(env_unsigned("LEONIDA_DIFF_WINDOW_MB", 1024)) << 20;
        cap_bytes_ = std::min<VkDeviceSize>(cap_bytes_, dev_.arena.size) & ~VkDeviceSize(4095);
        bits_bytes_ = cap_bytes_ / 32;  // a bit per dword of the window
        const bool allow_host = env_unsigned("LEONIDA_DIFF_HOST_SNAPSHOTS", 0) != 0;
        const VkDevice device = dev_.info.device;
        const auto make_buffer = [&](VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags required,
                                     VkMemoryPropertyFlags preferred, VkBuffer& buffer, VkDeviceMemory& memory,
                                     VkDeviceAddress& address, void** mapped, VkMemoryPropertyFlags* chosen) {
            VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            info.size = size;
            info.usage = usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
            dev_.share(info);
            if (vk.vkCreateBuffer(device, &info, nullptr, &buffer) != VK_SUCCESS) return false;
            VkMemoryRequirements requirements{};
            vk.vkGetBufferMemoryRequirements(device, buffer, &requirements);
            memory = dev_.allocate(requirements, required, preferred, chosen, true);
            if (!memory || vk.vkBindBufferMemory(device, buffer, memory, 0) != VK_SUCCESS) return false;
            VkBufferDeviceAddressInfo bda{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
            bda.buffer = buffer;
            address = vk.vkGetBufferDeviceAddress(device, &bda);
            if (mapped && vk.vkMapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, mapped) != VK_SUCCESS) return false;
            return true;
        };
        const VkMemoryPropertyFlags snapshot_required = allow_host ? 0 : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        VkMemoryPropertyFlags placed[3] = {};
        for (int i = 0; i < 2; ++i)
            if (!make_buffer(cap_bytes_, VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                             snapshot_required, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, snap_[i], snap_mem_[i],
                             snap_addr_[i], nullptr, &placed[i])) {
                std::fprintf(stderr, "[diff] cannot allocate two %llu MiB snapshot buffers in %s (LEONIDA_DIFF_WINDOW_MB "
                                     "makes them smaller; LEONIDA_DIFF_HOST_SNAPSHOTS=1 allows system memory)\n",
                             static_cast<unsigned long long>(cap_bytes_ >> 20), allow_host ? "any memory" : "video memory");
                return false;
            }
        if (!make_buffer(bits_bytes_, VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                         snapshot_required, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, bits_buf_, bits_mem_, bits_addr_, nullptr,
                         &placed[2]))
            return false;
        void* mapped = nullptr;
        if (!make_buffer(VkDeviceSize(kSlots) * kSlotBytes,
                         VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0, res_buf_, res_mem_,
                         res_addr_, &mapped, nullptr))
            return false;
        res_map_ = static_cast<std::uint8_t*>(mapped);
        std::memset(res_map_, 0, std::size_t(kSlots) * kSlotBytes);
        for (unsigned i = kSlots; i-- > 0;) free_slots_.push_back(i);
        VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, 56};
        VkPipelineLayoutCreateInfo layout_info{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        layout_info.pushConstantRangeCount = 1;
        layout_info.pPushConstantRanges = &push;
        if (vk.vkCreatePipelineLayout(device, &layout_info, nullptr, &layout_) != VK_SUCCESS) return false;
        VkShaderModuleCreateInfo module_info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        module_info.codeSize = sizeof(leonida::diff_exec_spirv);
        module_info.pCode = leonida::diff_exec_spirv;
        VkShaderModule module = VK_NULL_HANDLE;
        if (vk.vkCreateShaderModule(device, &module_info, nullptr, &module) != VK_SUCCESS) return false;
        VkComputePipelineCreateInfo pipeline_info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        pipeline_info.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        pipeline_info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        pipeline_info.stage.module = module;
        pipeline_info.stage.pName = "main";
        pipeline_info.layout = layout_;
        if (vk.vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &pipeline_info, nullptr, &pipe_) != VK_SUCCESS)
            return false;
        poller_ = std::thread([this] { poll(); });
        const auto where = [](VkMemoryPropertyFlags f) { return (f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) ? "video" : "system"; };
        std::fprintf(stderr,
                     "[diff] differential execution on: old pack %s (%zu programs); %u job(s) per program, one per %u "
                     "dispatches; window up to %llu MiB of the arena; snapshots in %s memory\n",
                     alt_dir_.string().c_str(), alt_by_name_.size(), runs_, every_,
                     static_cast<unsigned long long>(cap_bytes_ >> 20), where(placed[0] & placed[1]));
        return true;
    }

    // The arena's live part up to the window's cap, minus the descriptor heaps the CPU rewrites all the time.
    Window live_window() {
        Window out;
        const VkDeviceSize begin = (dev_.arena.first + 3) & ~VkDeviceSize(3);
        out.live_end = std::min<VkDeviceSize>((dev_.arena.peak_end + 4095) & ~VkDeviceSize(4095), dev_.arena.size);
        out.window_end = std::min<VkDeviceSize>(out.live_end, cap_bytes_);
        out.truncated = out.live_end > out.window_end;
        const VkDeviceSize end = out.window_end;
        if (end <= begin) return out;
        {
            std::unique_lock lock(dev_.console_heap_mutex, std::try_to_lock);
            if (lock.owns_lock()) {
                excluded_.clear();
                for (const auto& heap : dev_.console_heaps)
                    if (heap && heap->shader_va < dev_.arena.size)
                        excluded_.push_back({heap->shader_va, heap->shader_va + heap->bytes + heap->guard});
                std::sort(excluded_.begin(), excluded_.end(),
                          [](const Span& a, const Span& b) { return a.begin < b.begin; });
            }
        }
        VkDeviceSize at = begin;
        for (const Span& hole : excluded_) {
            if (hole.end <= at) continue;
            if (hole.begin >= end) break;
            out.excluded += std::min(hole.end, end) - std::max(hole.begin, at);
            if (hole.begin > at) out.spans.push_back({at, std::min(hole.begin, end)});
            at = std::max(at, hole.end);
        }
        if (at < end) out.spans.push_back({at, end});
        for (Span& s : out.spans) {
            s.begin &= ~VkDeviceSize(3);
            s.end &= ~VkDeviceSize(3);
        }
        out.spans.erase(std::remove_if(out.spans.begin(), out.spans.end(),
                                       [](const Span& s) { return s.end <= s.begin; }), out.spans.end());
        return out;
    }

    void poll() {
        FILE* log = nullptr;
        char path[MAX_PATH] = {};
        if (const DWORD n = GetEnvironmentVariableA("LEONIDA_DIFF_LOG", path, sizeof(path)); n && n < sizeof(path))
            log = std::fopen(path, "ab");
        while (!stop_.load()) {
            Sleep(250);
            std::vector<Job> finished;
            {
                std::lock_guard lock(jobs_mutex_);
                for (auto it = jobs_.begin(); it != jobs_.end();) {
                    const volatile std::uint32_t* done =
                        reinterpret_cast<const volatile std::uint32_t*>(res_map_ + std::size_t(it->slot) * kSlotBytes);
                    if (*done == kDone) {
                        finished.push_back(std::move(*it));
                        it = jobs_.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
            for (const Job& job : finished) {
                report(job, log);
                std::lock_guard lock(jobs_mutex_);
                free_slots_.push_back(job.slot);  // read: the slot can take another job
            }
        }
        if (log) std::fclose(log);
    }

    void report(const Job& job, FILE* log) {
        const Result r = *reinterpret_cast<const Result*>(res_map_ + std::size_t(job.slot) * kSlotBytes + kHeader);
        leonida::diff_exec::Counts counts;
        counts.wrote = r.wrote;
        counts.unstable = r.unstable;
        counts.extra = r.extra;
        counts.missing = r.missing;
        counts.value = r.value;
        counts.low8 = r.low8;
        counts.truncated = job.window.truncated;
        const leonida::diff_exec::Verdict verdict = leonida::diff_exec::decide(counts);
        const auto mib = [](VkDeviceSize b) { return static_cast<unsigned long long>(b >> 20); };
        std::fprintf(stderr,
                     "[diff] %s #%u grid %ux%ux%u: %s: old wrote %u, old unstable %u; new differs: extra %u, missing %u, "
                     "value %u (low8 %u); window %llu of %llu MiB live%s, heaps left out %llu MiB",
                     job.name.c_str(), job.occurrence, job.x, job.y, job.z, leonida::diff_exec::name(verdict), r.wrote,
                     r.unstable, r.extra, r.missing, r.value, r.low8, mib(job.window.bytes()), mib(job.window.live_end),
                     job.window.truncated ? " (CUT: the arena is larger than the window)" : "", mib(job.window.excluded));
        if (leonida::diff_exec::real_differences(counts)) {
            std::fprintf(stderr, "; first at arena+0x%llx", static_cast<unsigned long long>(std::uint64_t(r.first) * 4));
            static const char* const kinds[3] = {"extra", "missing", "value"};
            for (unsigned c = 0; c < 3; ++c)
                for (unsigned k = 0; k < std::min(r.seen[c], 4u); ++k) {
                    const std::uint32_t* s = &r.samples[(c * 4 + k) * 3];
                    std::fprintf(stderr, " [%s +0x%llx new=%08x old=%08x]", kinds[c],
                                 static_cast<unsigned long long>(std::uint64_t(s[0]) * 4), s[1], s[2]);
                }
        }
        std::fprintf(stderr, "\n");
        if (log) {
            std::fprintf(log,
                         "{\"name\":\"%s\",\"occurrence\":%u,\"grid\":[%u,%u,%u],\"verdict\":\"%s\",\"wrote\":%u,"
                         "\"unstable\":%u,\"extra\":%u,\"missing\":%u,\"value\":%u,\"low8\":%u,\"first\":%llu,"
                         "\"window_mib\":%llu,\"live_mib\":%llu,\"excluded_mib\":%llu,\"truncated\":%s}\n",
                         job.name.c_str(), job.occurrence, job.x, job.y, job.z, leonida::diff_exec::name(verdict), r.wrote,
                         r.unstable, r.extra, r.missing, r.value, r.low8,
                         static_cast<unsigned long long>(leonida::diff_exec::real_differences(counts)
                                                             ? std::uint64_t(r.first) * 4 : 0),
                         mib(job.window.bytes()), mib(job.window.live_end), mib(job.window.excluded),
                         job.window.truncated ? "true" : "false");
            std::fflush(log);
        }
    }

    DeviceState& dev_;
    std::filesystem::path alt_dir_;
    leonida::ShaderLibrary alt_lib_;                                   // the old pack, with its own entries
    std::unordered_map<std::string, const leonida::ShaderEntry*> alt_by_name_;
    unsigned runs_ = 3, every_ = 100;
    std::uint64_t after_ms_ = 0;
    std::uint64_t swap_ms_ = 0;                  // LEONIDA_DIFF_SWAP, in ms; 0: comparison jobs
    std::atomic<std::uint64_t> turn_{~0ull};     // the last turn logged
    std::vector<std::string> only_;
    std::string arm_path_;
    std::atomic<std::uint64_t> arm_checked_ms_{0};
    std::atomic<bool> armed_{false};
    VkDeviceSize cap_bytes_ = 0, bits_bytes_ = 0;
    VkBuffer snap_[2] = {};
    VkDeviceMemory snap_mem_[2] = {};
    VkDeviceAddress snap_addr_[2] = {};
    VkBuffer bits_buf_ = VK_NULL_HANDLE;
    VkDeviceMemory bits_mem_ = VK_NULL_HANDLE;
    VkDeviceAddress bits_addr_ = 0;
    VkBuffer res_buf_ = VK_NULL_HANDLE;
    VkDeviceMemory res_mem_ = VK_NULL_HANDLE;
    VkDeviceAddress res_addr_ = 0;
    std::uint8_t* res_map_ = nullptr;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkPipeline pipe_ = VK_NULL_HANDLE;
    std::atomic<bool> slots_logged_{false}, empty_logged_{false}, stop_{false};
    std::mutex jobs_mutex_;
    std::vector<unsigned> free_slots_;
    std::vector<Job> jobs_;
    std::vector<Span> excluded_;
    std::thread poller_;
};
