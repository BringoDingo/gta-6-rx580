# atomic_probe

A stand-alone Vulkan check that a shader's atomic adds, plain stores and compare-exchanges reach a buffer the
shader addresses by device address, in each kind of memory the runtime's GPU address arena may live in (system memory,
the host-visible device-local window, device-local memory read back by a copy). It reads only after the fence.

Why it exists: the descriptor-probe logger (`LEONIDA_XLAT_DESC_LOG`) counts with atomics at an arena offset; when its counters
read zero, this tells whether the card and memory type take such atomics at all. Expected output: `counter=64`,
`plain=0xbeef`, `cas=0x1234` for every case.

Build (MSVC, Vulkan SDK):

    glslc --target-env=vulkan1.2 atomic_probe.comp -o atomic_probe.spv
    cl /EHsc /I <VulkanSDK>\Include atomic_probe.cpp /link /LIBPATH:<VulkanSDK>\Lib vulkan-1.lib
    atomic_probe.exe [atomic_probe.spv]
