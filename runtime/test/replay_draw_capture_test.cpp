// LEONIDA_DRAW_CAPTURE in the replay (runtime/src/vulkan_replay.h, draw_capture.h): what a captured draw records.
//   - A draw with a variant pipeline: the targets are copied aside, the variant draws, its picture is copied out, the
//     targets are restored from the first copy, the pack's pipeline draws last (so the frame goes on as it was) and its
//     picture is copied out, then a barrier makes the copies readable by the host.
//   - A draw with no variant records one run and one copy out. A draw that is not part of the frame, or one the filters
//     refuse, records exactly what it did before.
//   - The depth and stencil planes are copied aside and back with the colour.
// No GPU: the Vulkan calls are recorded, the staging memory is a vector.
#include "test_temp_dir.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#ifdef _WIN32
#include <stdlib.h>
static void set_env(const char* k, const char* v) { _putenv_s(k, v); }
#else
static void set_env(const char* k, const char* v) { setenv(k, v, 1); }
#endif

#include "../src/vulkan_replay.h"

namespace {
using namespace leonida;

std::vector<std::string> events;  // everything recorded, in order
bool ok_flags_seen = false;
struct Copy {
    bool to_buffer;
    VkImageAspectFlags aspect;
    VkDeviceSize offset;
};
std::vector<Copy> copies;

template<class T>
T handle(std::uintptr_t n) {
    return reinterpret_cast<T>(n);
}
bool check(bool condition, const char* description) {
    if (!condition) std::fprintf(stderr, "FAIL: %s\n", description);
    return condition;
}

VKAPI_ATTR void VKAPI_CALL cmd_barrier(VkCommandBuffer, VkPipelineStageFlags, VkPipelineStageFlags, VkDependencyFlags,
                                       std::uint32_t memory_count, const VkMemoryBarrier* memory, std::uint32_t,
                                       const VkBufferMemoryBarrier*, std::uint32_t image_count,
                                       const VkImageMemoryBarrier*) {
    if (image_count) events.push_back("image_barrier");
    else if (memory_count && (memory->dstAccessMask & VK_ACCESS_HOST_READ_BIT)) events.push_back("host_barrier");
    else events.push_back("barrier");
}
VKAPI_ATTR void VKAPI_CALL cmd_bind_pipeline(VkCommandBuffer, VkPipelineBindPoint point, VkPipeline pipeline) {
    if (point == VK_PIPELINE_BIND_POINT_GRAPHICS)
        events.push_back("bind " + std::to_string(reinterpret_cast<std::uintptr_t>(pipeline)));
}
VKAPI_ATTR void VKAPI_CALL cmd_image_to_buffer(VkCommandBuffer, VkImage, VkImageLayout, VkBuffer, std::uint32_t count,
                                               const VkBufferImageCopy* regions) {
    events.push_back("out");
    for (std::uint32_t i = 0; i < count; ++i) copies.push_back({true, regions[i].imageSubresource.aspectMask, regions[i].bufferOffset});
}
VKAPI_ATTR void VKAPI_CALL cmd_buffer_to_image(VkCommandBuffer, VkBuffer, VkImage, VkImageLayout, std::uint32_t count,
                                               const VkBufferImageCopy* regions) {
    events.push_back("in");
    for (std::uint32_t i = 0; i < count; ++i) copies.push_back({false, regions[i].imageSubresource.aspectMask, regions[i].bufferOffset});
}

std::vector<std::pair<VkDeviceSize, std::uint32_t>> fills;  // (offset, data) of every vkCmdFillBuffer
VKAPI_ATTR void VKAPI_CALL cmd_fill(VkCommandBuffer, VkBuffer, VkDeviceSize offset, VkDeviceSize size, std::uint32_t data) {
    events.push_back("fill");
    if (size == 16) fills.push_back({offset, data});
}

std::size_t count(const char* name) {
    std::size_t n = 0;
    for (const auto& e : events) n += e == name;
    return n;
}
}  // namespace

int main() {
    using namespace leonida;
    static const testfiles::ScratchDir dir("replay_draw_capture_test");
    set_env("LEONIDA_DRAW_CAPTURE", dir.path().string().c_str());
    set_env("LEONIDA_DRAW_CAPTURE_PS", "wanted");
    set_env("LEONIDA_DRAW_CAPTURE_MB", "64");
    set_env("LEONIDA_DRAW_CAPTURE_SETTLE_S", "0");
    set_env("LEONIDA_DRAW_CAPTURE_STEADY", "1");

    bool ok = true;
    ReplayFunctions vk{};
    vk.begin_rendering = +[](VkCommandBuffer, const VkRenderingInfo*) { events.push_back("begin"); };
    vk.end_rendering = +[](VkCommandBuffer) { events.push_back("end"); };
    vk.bind_pipeline = cmd_bind_pipeline;
    vk.pipeline_barrier = cmd_barrier;
    vk.copy_image_to_buffer = cmd_image_to_buffer;
    vk.copy_buffer_to_image = cmd_buffer_to_image;
    vk.fill_buffer = cmd_fill;
    vk.push_constants = +[](VkCommandBuffer, VkPipelineLayout, VkShaderStageFlags, std::uint32_t, std::uint32_t, const void*) {};
    vk.set_viewport = +[](VkCommandBuffer, std::uint32_t, std::uint32_t, const VkViewport*) {};
    vk.set_scissor = +[](VkCommandBuffer, std::uint32_t, std::uint32_t, const VkRect2D*) {};
    vk.set_primitive_topology = +[](VkCommandBuffer, VkPrimitiveTopology) {};
    vk.set_primitive_restart_enable = +[](VkCommandBuffer, VkBool32) {};
    vk.set_stencil_reference = +[](VkCommandBuffer, VkStencilFaceFlags, std::uint32_t) {};
    vk.set_blend_constants = +[](VkCommandBuffer, const float*) {};
    vk.bind_vertex_buffers2 = +[](VkCommandBuffer, std::uint32_t, std::uint32_t, const VkBuffer*, const VkDeviceSize*,
                                  const VkDeviceSize*, const VkDeviceSize*) {};
    vk.draw = +[](VkCommandBuffer, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t) { events.push_back("draw"); };

    // The staging memory and the frame: four steady pictures arm the frame after serial 5.
    constexpr VkDeviceSize base = 256, size = 64ull << 20;
    std::vector<std::uint8_t> memory(size);
    auto& controller = draw_capture::Controller::get();
    controller.configure(handle<VkBuffer>(77), base, size, memory.data());

    // A pipeline built in the background answers "not ready" (null) until its build is done. prepare() asks for the variant
    // on every frame, captured or not, so it is ready when the capture frame comes: the first three answers are null, the
    // fourth succeeds, and the captured frame (the fifth ask) finds it. Run through prepare(), as the game does.
    {
        int asked = 0;
        GraphicsPipeline async{};
        async.pipeline = handle<VkPipeline>(10);
        async.ps_name = "_PS_wanted_Wrapped";
        async.ps_alt_ready = true;
        async.color_formats = {VK_FORMAT_R8G8B8A8_UNORM};
        async.variant = [&](std::uint32_t flags) {
            ok_flags_seen |= (flags & GraphicsPipeline::ps_alt) != 0;
            return ++asked > 3 ? handle<VkPipeline>(11) : VkPipeline(VK_NULL_HANDLE);
        };
        ReplayFunctions pv = vk;
        pv.bind_index_buffer = +[](VkCommandBuffer, VkBuffer, VkDeviceSize, VkIndexType) {};
        pv.draw_indexed = +[](VkCommandBuffer, std::uint32_t, std::uint32_t, std::uint32_t, std::int32_t, std::uint32_t) {};
        pv.graphics_pipeline = [&](std::uintptr_t) -> const GraphicsPipeline* { return &async; };
        pv.buffer_at = [](std::uint64_t, std::uint64_t&, VkBuffer& buffer, VkDeviceSize& offset) {
            buffer = handle<VkBuffer>(9), offset = 0;
            return true;
        };
        pv.image_view = [](const ResourceBinding&, const VkImageSubresourceRange&) { return handle<VkImageView>(8); };
        static const ResourceBinding target = [] {
            ResourceBinding b{};
            b.image = handle<VkImage>(10), b.format = VK_FORMAT_R8G8B8A8_UNORM, b.width = b.height = 16, b.not_zeroed = true;
            return b;
        }();
        const auto resolve_target = [](ResourceId) -> const ResourceBinding* { return &target; };
        CommandList list;
        Draw d{};
        d.pipeline = 1, d.count = 3, d.instances = 1;
        auto views = std::make_shared<DrawViews>();
        views->render_targets[0] = {1, 0, 0, 1};
        d.views = views;
        list.draw(d);
        list.close();
        const auto prepare_one = [&](PreparedList& out) { return prepare(list, resolve_target, pv, out); };
        PreparedList idle[4];
        for (int i = 0; i < 4; ++i) ok &= check(prepare_one(idle[i]) == ReplayResult::success, "a draw prepares");
        ok &= check(asked == 4, "the variant is asked for once per prepared draw, on frames that are not captured too");
        ok &= check(ok_flags_seen, "it is asked for with the pixel-shader swap bit");
        ok &= check(!idle[3].draws[0].capture && !idle[3].draws[0].pipeline_b,
                    "outside the captured frame the answer is not kept");
        // The frame to capture: the controller is armed by steady pictures, and the replay's frame counter is that frame.
        std::vector<std::uint8_t> still(64 * 36 * 3);
        for (std::size_t i = 0; i < still.size(); ++i) still[i] = (i / 3 % 64) < 32 ? 200 : 30;
        controller.note_presented(5, 64, 36, still.data());
        controller.note_presented(5, 64, 36, still.data());
        submit_phases::totals().present_serial.store(6);
        PreparedList frame;
        ok &= check(prepare_one(frame) == ReplayResult::success && asked == 5, "the captured frame asks once more");
        ok &= check(frame.draws[0].capture && frame.draws[0].pipeline_b == handle<VkPipeline>(11),
                    "the captured frame finds the variant that was not ready at first");
        events.clear();
        copies.clear();
        fills.clear();
        emit(frame, VK_NULL_HANDLE, pv);
        ok &= check(count("draw") == 2 && count("bind 11") == 1 && events.back() == "host_barrier",
                    "and runs the draw with both pixel shaders");
    }
    std::vector<std::uint8_t> picture(64 * 36 * 3);
    for (std::size_t i = 0; i < picture.size(); ++i) picture[i] = (i / 3 % 64) < 32 ? 200 : 30;
    bool ok_unused = true;
    (void)ok_unused;
    ok &= check(controller.capturing(6), "the captured frame is still open for the draws that follow");

    // One colour target (RGBA8, 32 x 16) and a depth/stencil target (D32S8), bound to a pack pipeline named "wanted".
    GraphicsPipeline graphics{};
    graphics.pipeline = handle<VkPipeline>(10);
    graphics.ps_name = "_PS_wanted_Wrapped";
    graphics.depth_aspects = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    graphics.color_formats = {VK_FORMAT_R8G8B8A8_UNORM};
    graphics.depth_format = VK_FORMAT_D32_SFLOAT_S8_UINT;

    const auto attachment = [](ResourceId id, VkFormat format, VkImageAspectFlags aspects) {
        detail::PreparedDraw::Attachment a;
        a.id = id;
        a.binding.image = handle<VkImage>(100 + id);
        a.binding.format = format;
        a.binding.aspects = aspects;
        a.binding.width = 32, a.binding.height = 16;
        a.binding.not_zeroed = true;  // no first-use zero fill in this test
        a.range = {aspects, 0, 1, 0, 1};
        a.view = handle<VkImageView>(200 + id);
        return a;
    };
    const auto emit_one = [&](bool capture, VkPipeline variant, bool with_depth) {
        events.clear();
        fills.clear();
        copies.clear();
        Draw draw{};
        draw.pipeline = 1;
        draw.count = 3, draw.instances = 1;
        CommandList list;
        if (!list.draw(draw) || !list.close()) return false;
        PreparedList prepared;
        prepared.list = &list;
        prepared.commands.resize(1);
        prepared.commands[0].draw = 0;
        auto& entry = prepared.draws.emplace_back();
        entry.graphics = &graphics;
        entry.pipeline = graphics.pipeline;
        entry.pipeline_b = variant;
        entry.capture = capture;
        entry.area = {32, 16};
        entry.colors.push_back(attachment(1, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT));
        if (with_depth)
            entry.depth = attachment(2, VK_FORMAT_D32_SFLOAT_S8_UINT, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
        emit(prepared, VK_NULL_HANDLE, vk);
        return true;
    };

    // Not part of the frame: nothing but the draw.
    ok &= check(emit_one(false, handle<VkPipeline>(11), true), "a plain draw emits");
    ok &= check(count("out") == 0 && count("in") == 0 && count("draw") == 1 && count("bind 10") == 1 && count("bind 11") == 0,
                "a draw outside the captured frame records no copies and one run");

    // Captured with a variant: out(pre) draw(variant) out in draw(pack) out.
    ok &= check(emit_one(true, handle<VkPipeline>(11), true), "a captured draw emits");
    ok &= check(count("draw") == 2, "both versions are drawn");
    ok &= check(count("bind 11") == 1 && count("bind 10") == 1, "each pipeline is bound once");
    std::size_t bind_variant = 0, bind_pack = 0, in_at = 0;
    for (std::size_t i = 0; i < events.size(); ++i) {
        if (events[i] == "bind 11") bind_variant = i;
        if (events[i] == "bind 10") bind_pack = i;
        if (events[i] == "in" && !in_at) in_at = i;
    }
    ok &= check(bind_variant && bind_variant < in_at && in_at < bind_pack, "the variant runs first, the restore sits between, the pack runs last");
    ok &= check(events.back() == "host_barrier", "the host barrier ends the capture");
    ok &= check(events.size() > 2 && events[events.size() - 2] == "fill",
                "the marker is filled after the copies and before the host barrier");
    ok &= check(fills.size() == 1 && fills[0].second == draw_capture::marker_value, "one marker, filled with its value");
    // out: colour pre, depth + stencil pre, colour variant, (restore: in colour, in depth+stencil), colour normal.
    // Copies are per region: the depth plane and the stencil plane are two regions of one call.
    ok &= check(count("out") == 4 && count("in") == 2, "four copies out (pre colour, pre depth, variant, pack) and two back");
    std::size_t out_colour = 0, out_depth = 0, in_colour = 0, in_depth = 0;
    for (const auto& c : copies) {
        if (c.to_buffer && c.aspect == VK_IMAGE_ASPECT_COLOR_BIT) ++out_colour;
        if (c.to_buffer && c.aspect != VK_IMAGE_ASPECT_COLOR_BIT) ++out_depth;
        if (!c.to_buffer && c.aspect == VK_IMAGE_ASPECT_COLOR_BIT) ++in_colour;
        if (!c.to_buffer && c.aspect != VK_IMAGE_ASPECT_COLOR_BIT) ++in_depth;
    }
    ok &= check(out_colour == 3 && out_depth == 2 && in_colour == 1 && in_depth == 2,
                "colour out three times and back once; depth and stencil out once and back once");
    // The variant's picture and the pack's go to different offsets; the restore reads the offset the first copy wrote.
    VkDeviceSize pre = ~0ull, variant_at = ~0ull, pack_at = ~0ull, restore_at = ~0ull;
    int colour_out = 0;
    for (const auto& c : copies) {
        if (c.aspect != VK_IMAGE_ASPECT_COLOR_BIT) continue;
        if (c.to_buffer) (colour_out == 0 ? pre : colour_out == 1 ? variant_at : pack_at) = c.offset, ++colour_out;
        else restore_at = c.offset;
    }
    ok &= check(pre != variant_at && variant_at != pack_at && pre != pack_at && restore_at == pre,
                "three staging regions for the colour target, restored from the first");
    ok &= check(pre >= base + controller.depth_capacity(), "colour regions lie past the depth backup");

    // The next frame ends the capture; the controller has two draws' worth (this one).
    // A second draw in the same frame, without a variant: one run, one copy out.
    ok &= check(emit_one(true, VK_NULL_HANDLE, true), "a captured draw without a variant emits");
    ok &= check(count("draw") == 1 && count("out") == 1 && count("in") == 0 && events.back() == "host_barrier",
                "without a variant: one run, the picture copied out, no restore");

    // A shader the filter does not name is not captured, even in the frame.
    graphics.ps_name = "_PS_other_Wrapped";
    ok &= check(emit_one(true, handle<VkPipeline>(11), true), "a draw of another shader emits");
    ok &= check(count("out") == 0 && count("draw") == 1 && count("bind 11") == 0, "another shader records one plain run");

    std::printf(ok ? "replay_draw_capture_test: ok\n" : "replay_draw_capture_test: FAILED\n");
    return ok ? 0 : 1;
}
