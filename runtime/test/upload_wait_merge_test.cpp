// src/upload_wait_merge.h: the table of waits not yet sent, the patch that adds one to a VkSubmitInfo, the narrow stage mask, and a
// fake queue that counts the submissions an upload stream needs with and without merging. Portable, CPU only, no game data.
#include "../src/upload_wait_merge.h"

#include <cstdio>
#include <cstring>

#define EXPECT(condition) do { \
    if (!(condition)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #condition); return 1; } \
} while (0)

namespace uw = leonida::upload_wait;

int main() {
    // Merging is on by default (LEONIDA_UPLOAD_MERGE_WAITS=0 turns it off); the narrow barrier is off.
    EXPECT(uw::merge_enabled() && !uw::narrow_enabled());

    const VkSemaphore sem = reinterpret_cast<VkSemaphore>(std::uintptr_t(0x10));
    const VkSemaphore other_sem = reinterpret_cast<VkSemaphore>(std::uintptr_t(0x20));
    const VkQueue queue_a = reinterpret_cast<VkQueue>(std::uintptr_t(0xA)), queue_b = reinterpret_cast<VkQueue>(std::uintptr_t(0xB));

    {  // The table keeps the highest value per queue, hands it out once, and refuses a different semaphore.
        uw::Table t;
        EXPECT(!t.any());
        EXPECT(t.defer(queue_a, sem, 5) && t.defer(queue_a, sem, 9) && t.defer(queue_a, sem, 7));
        EXPECT(t.defer(queue_b, sem, 3));
        EXPECT(!t.defer(queue_a, other_sem, 11));
        uw::Pending p;
        EXPECT(t.take(queue_a, p) && p.semaphore == sem && p.value == 9);
        EXPECT(!t.take(queue_a, p));
        EXPECT(t.any());
        t.put_back(queue_a, p);
        EXPECT(t.take(queue_a, p) && p.value == 9);
        EXPECT(t.take(queue_b, p) && p.value == 3 && !t.any());
        EXPECT(t.defer(queue_a, sem, 1) && t.any());
        t.clear();
        EXPECT(!t.any() && !t.take(queue_a, p));
    }
    {  // A submission with no waits and no chain gets one timeline wait on all commands.
        VkSubmitInfo in{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        uw::Patched out;
        EXPECT(uw::patch_submit(in, {sem, 42}, out));
        EXPECT(out.info.waitSemaphoreCount == 1 && out.info.pWaitSemaphores[0] == sem);
        EXPECT(out.info.pWaitDstStageMask[0] == VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        const auto* t = static_cast<const VkTimelineSemaphoreSubmitInfo*>(out.info.pNext);
        EXPECT(t && t->sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO);
        EXPECT(t->waitSemaphoreValueCount == 1 && t->pWaitSemaphoreValues[0] == 42 && t->signalSemaphoreValueCount == 0);
    }
    {  // Existing waits, their values and stages, and the signal side survive; a chain behind the timeline info is kept.
        const VkSemaphore waits[2] = {other_sem, other_sem};
        const VkPipelineStageFlags stages[2] = {VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT};
        const std::uint64_t wait_values[2] = {7, 8}, signal_values[1] = {99};
        const VkSemaphore signals[1] = {other_sem};
        VkBaseInStructure tail{VK_STRUCTURE_TYPE_MAX_ENUM, nullptr};
        VkTimelineSemaphoreSubmitInfo old{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, &tail, 2, wait_values, 1, signal_values};
        VkSubmitInfo in{VK_STRUCTURE_TYPE_SUBMIT_INFO, &old, 2, waits, stages, 3, nullptr, 1, signals};
        uw::Patched out;
        EXPECT(uw::patch_submit(in, {sem, 42}, out));
        EXPECT(out.info.waitSemaphoreCount == 3 && out.info.pWaitSemaphores[0] == other_sem && out.info.pWaitSemaphores[2] == sem);
        EXPECT(out.info.pWaitDstStageMask[0] == VK_PIPELINE_STAGE_TRANSFER_BIT &&
               out.info.pWaitDstStageMask[1] == VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT &&
               out.info.pWaitDstStageMask[2] == VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        EXPECT(out.info.commandBufferCount == 3 && out.info.signalSemaphoreCount == 1);
        const auto* t = static_cast<const VkTimelineSemaphoreSubmitInfo*>(out.info.pNext);
        EXPECT(t->waitSemaphoreValueCount == 3 && t->pWaitSemaphoreValues[0] == 7 && t->pWaitSemaphoreValues[1] == 8 &&
               t->pWaitSemaphoreValues[2] == 42);
        EXPECT(t->signalSemaphoreValueCount == 1 && t->pSignalSemaphoreValues[0] == 99 && t->pNext == &tail);
        EXPECT(old.waitSemaphoreValueCount == 2);  // the original is untouched
    }
    {  // Fewer values than waits (binary semaphores): padded with zeros so the counts agree.
        const VkSemaphore waits[2] = {other_sem, other_sem};
        const VkPipelineStageFlags stages[2] = {VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT};
        const std::uint64_t wait_values[1] = {5};
        VkTimelineSemaphoreSubmitInfo old{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, nullptr, 1, wait_values, 0, nullptr};
        VkSubmitInfo in{VK_STRUCTURE_TYPE_SUBMIT_INFO, &old, 2, waits, stages};
        uw::Patched out;
        EXPECT(uw::patch_submit(in, {sem, 6}, out));
        const auto* t = static_cast<const VkTimelineSemaphoreSubmitInfo*>(out.info.pNext);
        EXPECT(t->waitSemaphoreValueCount == 3 && t->pWaitSemaphoreValues[0] == 5 && t->pWaitSemaphoreValues[1] == 0 &&
               t->pWaitSemaphoreValues[2] == 6);
    }
    {  // A chain that does not start with the timeline info is not rewritten.
        VkBaseInStructure other{VK_STRUCTURE_TYPE_MAX_ENUM, nullptr};
        VkSubmitInfo in{VK_STRUCTURE_TYPE_SUBMIT_INFO, &other};
        uw::Patched out;
        EXPECT(!uw::patch_submit(in, {sem, 1}, out));
    }
    {  // The stage masks: all commands by default; the narrow one names the image stages and not buffer-only or host stages.
        EXPECT(uw::outer_stages(false) == VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        const VkPipelineStageFlags n = uw::outer_stages(true);
        for (VkPipelineStageFlags need : {VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT,
                                          VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                          VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT})
            EXPECT((n & need) == need);
        for (VkPipelineStageFlags bad : {VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT,
                                         VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT,
                                         VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT})
            EXPECT((n & bad) == 0);
    }
    {  // A fake queue: 250 uploads to one other queue, which then submits once. Unmerged, every upload sends a wait
       // submission of its own (500 submissions); merged, the 250 transfers plus the other queue's one real submission.
        for (const bool merge : {false, true}) {
            uw::Table table;
            unsigned submissions = 0, waits_seen = 0;
            std::uint64_t highest = 0;
            for (std::uint64_t value = 1; value <= 250; ++value) {
                ++submissions;  // the transfer
                if (merge && table.defer(queue_b, sem, value)) continue;
                ++submissions;  // the empty wait submission
            }
            ++submissions;  // the other queue's real submission
            uw::Pending p;
            if (table.take(queue_b, p)) {
                VkSubmitInfo real{VK_STRUCTURE_TYPE_SUBMIT_INFO};
                uw::Patched out;
                EXPECT(uw::patch_submit(real, p, out));
                waits_seen = out.info.waitSemaphoreCount;
                highest = static_cast<const VkTimelineSemaphoreSubmitInfo*>(out.info.pNext)->pWaitSemaphoreValues[0];
            }
            if (merge) EXPECT(submissions == 251 && waits_seen == 1 && highest == 250);
            else EXPECT(submissions == 501 && waits_seen == 0);
        }
    }
    std::printf("upload_wait_merge: ok\n");
    return 0;
}
