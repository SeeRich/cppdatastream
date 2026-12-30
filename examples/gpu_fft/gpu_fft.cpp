#include "gpu_fft.hpp"

#include <volk.h>
#define VULKAN_HPP_NO_STRUCT_CONSTRUCTORS        // enables designated initializers
#define VULKAN_HPP_ENABLE_DYNAMIC_LOADER_TOOL 0  // volk loads the library
#include <vulkan/vulkan_raii.hpp>
// VkFFT calls the global vk* functions that volk provides, so it comes last.
#include <vkFFT.h>

#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <vector>

namespace {

using Sample = std::complex<float>;

void check(VkFFTResult result, const char* what)
{
    if(result != VKFFT_SUCCESS) {
        throw std::runtime_error(std::string(what) + ": " + getVkFFTErrorString(result));
    }
}

struct Buffer
{
    vk::raii::Buffer handle = nullptr;
    vk::raii::DeviceMemory memory = nullptr;
    Sample* mapped = nullptr;
};

std::uint32_t findMemory(const vk::PhysicalDeviceMemoryProperties& available,
                         std::uint32_t allowed,
                         std::initializer_list<vk::MemoryPropertyFlags> preferences)
{
    for(const auto wanted : preferences) {
        for(std::uint32_t i = 0; i < available.memoryTypeCount; ++i) {
            if((allowed >> i & 1U) && (available.memoryTypes[i].propertyFlags & wanted) == wanted) {
                return i;
            }
        }
    }
    throw std::runtime_error("no suitable Vulkan memory type");
}

PFN_vkGetInstanceProcAddr loadVulkan()
{
    if(volkInitialize() != VK_SUCCESS) {
        throw std::runtime_error("no Vulkan loader (libvulkan) on this machine");
    }
    return vkGetInstanceProcAddr;
}

int rank(vk::PhysicalDeviceType type)
{
    switch(type) {
        case vk::PhysicalDeviceType::eDiscreteGpu:
            return 0;
        case vk::PhysicalDeviceType::eIntegratedGpu:
            return 1;
        case vk::PhysicalDeviceType::eVirtualGpu:
            return 2;
        default:
            return 3;  // software rasterizers such as lavapipe
    }
}

}  // namespace

struct GpuFft::Impl
{
    Config config;
    std::string adapter;
    vk::DeviceSize bytes = 0;

    vk::raii::Context context{loadVulkan()};
    vk::raii::Instance instance = nullptr;
    vk::raii::PhysicalDevice physical = nullptr;
    std::uint32_t family = 0;
    vk::raii::Device device = nullptr;
    vk::raii::Queue queue = nullptr;
    vk::raii::CommandPool pool = nullptr;

    // VkFFT stores pointers to the handles it is given, so each slot lives at a
    // fixed address. A VkFFT application owns one descriptor set, i.e. it is
    // tied to one buffer, hence one application per slot.
    struct Slot
    {
        Buffer input, work, output;
        vk::raii::CommandBuffer commands = nullptr;
        vk::raii::Fence fence = nullptr;
        VkBuffer vkInput{}, vkWork{}, vkOutput{};
        VkFence vkFence{};
        pfUINT vkBytes{};
        VkFFTApplication fft{};
        ~Slot() { deleteVkFFT(&fft); }
    };
    VkPhysicalDevice vkPhysical{};
    VkDevice vkDevice{};
    VkQueue vkQueue{};
    VkCommandPool vkPool{};
    std::vector<std::unique_ptr<Slot>> slots;

    explicit Impl(const Config& c) : config(c), bytes(c.size * c.batch * sizeof(Sample))
    {
        createDevice();
        for(std::size_t i = 0; i < config.slots; ++i) {
            slots.push_back(std::make_unique<Slot>());
            prepare(*slots.back());
        }
    }
    ~Impl()
    {
        if(*device) {
            try {
                device.waitIdle();
            } catch(const vk::SystemError&) {  // device lost: nothing left to wait for
            }
        }
    }

    void createDevice()
    {
        const vk::ApplicationInfo app{.pApplicationName = "gpu-fft", .apiVersion = VK_API_VERSION_1_1};
        instance = vk::raii::Instance(context, vk::InstanceCreateInfo{.pApplicationInfo = &app});
        volkLoadInstance(*instance);

        auto devices = instance.enumeratePhysicalDevices();
        std::ranges::stable_sort(devices, {}, [](const auto& d) { return rank(d.getProperties().deviceType); });
        for(auto& candidate : devices) {
            const auto families = candidate.getQueueFamilyProperties();
            const auto compute = std::ranges::find_if(
                families, [](const auto& f) { return static_cast<bool>(f.queueFlags & vk::QueueFlagBits::eCompute); });
            if(compute == families.end())
                continue;
            family = static_cast<std::uint32_t>(compute - families.begin());
            physical = std::move(candidate);
            break;
        }
        if(!*physical)
            throw std::runtime_error("no Vulkan device with a compute queue");
        adapter = physical.getProperties().deviceName.data();

        const float priority = 1.0F;
        const vk::DeviceQueueCreateInfo queueInfo{
            .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
        device = vk::raii::Device(physical,
                                  vk::DeviceCreateInfo{.queueCreateInfoCount = 1, .pQueueCreateInfos = &queueInfo});
        queue = device.getQueue(family, 0);
        pool = vk::raii::CommandPool(device, vk::CommandPoolCreateInfo{.queueFamilyIndex = family});
        vkPhysical = *physical;
        vkDevice = *device;
        vkQueue = *queue;
        vkPool = *pool;
    }

    Buffer makeBuffer(std::initializer_list<vk::MemoryPropertyFlags> preferences)
    {
        Buffer b;
        b.handle = vk::raii::Buffer(
            device, vk::BufferCreateInfo{.size = bytes, .usage = vk::BufferUsageFlagBits::eStorageBuffer});
        const auto needs = b.handle.getMemoryRequirements();
        const auto available = physical.getMemoryProperties();
        const auto type = findMemory(available, needs.memoryTypeBits, preferences);
        b.memory = vk::raii::DeviceMemory(
            device, vk::MemoryAllocateInfo{.allocationSize = needs.size, .memoryTypeIndex = type});
        b.handle.bindMemory(*b.memory, 0);
        if(available.memoryTypes[type].propertyFlags & vk::MemoryPropertyFlagBits::eHostVisible) {
            b.mapped = static_cast<Sample*>(b.memory.mapMemory(0, VK_WHOLE_SIZE));
        }
        return b;
    }

    void prepare(Slot& s)
    {
        using Mem = vk::MemoryPropertyFlagBits;
        // Input and output are ordinary CPU memory that the GPU can also reach
        // (over PCIe on a discrete card). The FFT shader reads and writes it
        // directly, so there are no explicit copies to schedule.
        const auto host = Mem::eHostVisible | Mem::eHostCoherent;
        s.input = makeBuffer({host | Mem::eHostCached, host});
        s.output = makeBuffer({host | Mem::eHostCached, host});
        s.work = makeBuffer({Mem::eDeviceLocal});  // scratch, for sizes that need several passes
        s.fence = vk::raii::Fence(device, vk::FenceCreateInfo{});

        s.vkInput = *s.input.handle;
        s.vkWork = *s.work.handle;
        s.vkOutput = *s.output.handle;
        s.vkFence = *s.fence;
        s.vkBytes = bytes;
        VkFFTConfiguration c{};
        c.FFTdim = 1;
        c.size[0] = config.size;
        c.numberBatches = config.batch;
        c.physicalDevice = &vkPhysical;
        c.device = &vkDevice;
        c.queue = &vkQueue;
        c.commandPool = &vkPool;
        c.fence = &s.vkFence;
        c.makeForwardPlanOnly = 1;
        c.buffer = &s.vkWork;
        c.bufferSize = &s.vkBytes;
        c.isInputFormatted = c.isOutputFormatted = 1;  // = separate input/output buffers
        c.inputBuffer = &s.vkInput;
        c.outputBuffer = &s.vkOutput;
        c.inputBufferSize = c.outputBufferSize = &s.vkBytes;
        c.inputBufferStride[0] = c.outputBufferStride[0] = config.size;
        c.inputBufferStride[1] = c.outputBufferStride[1] = config.size;
        check(initializeVkFFT(&s.fft, c), "initializeVkFFT");
        record(s);
    }

    // Recorded once, submitted many times.
    void record(Slot& s)
    {
        s.commands = std::move(device.allocateCommandBuffers({.commandPool = *pool, .commandBufferCount = 1}).front());
        s.commands.begin(vk::CommandBufferBeginInfo{});
        VkCommandBuffer raw = *s.commands;
        VkFFTLaunchParams launch{};
        launch.commandBuffer = &raw;
        launch.buffer = &s.vkWork;
        launch.inputBuffer = &s.vkInput;
        launch.outputBuffer = &s.vkOutput;
        check(VkFFTAppend(&s.fft, -1, &launch), "VkFFTAppend");  // -1 = forward
        // Make the results visible to the CPU once the fence signals.
        s.commands.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader,
                                   vk::PipelineStageFlagBits::eHost,
                                   {},
                                   vk::MemoryBarrier{.srcAccessMask = vk::AccessFlagBits::eShaderWrite,
                                                     .dstAccessMask = vk::AccessFlagBits::eHostRead},
                                   {},
                                   {});
        s.commands.end();
    }
};

GpuFft::GpuFft(const Config& config) : _impl(std::make_unique<Impl>(config)) {}
GpuFft::~GpuFft() = default;
GpuFft::GpuFft(GpuFft&&) noexcept = default;
GpuFft& GpuFft::operator=(GpuFft&&) noexcept = default;

const std::string& GpuFft::adapter() const { return _impl->adapter; }
const GpuFft::Config& GpuFft::config() const { return _impl->config; }

std::span<Sample> GpuFft::input(std::size_t slot)
{
    return {_impl->slots.at(slot)->input.mapped, _impl->config.size * _impl->config.batch};
}
std::span<const Sample> GpuFft::output(std::size_t slot) const
{
    return {_impl->slots.at(slot)->output.mapped, _impl->config.size * _impl->config.batch};
}
void GpuFft::submit(std::size_t slot)
{
    auto& s = *_impl->slots.at(slot);
    const vk::CommandBuffer commands = *s.commands;
    _impl->queue.submit(vk::SubmitInfo{.commandBufferCount = 1, .pCommandBuffers = &commands}, *s.fence);
}
void GpuFft::wait(std::size_t slot)
{
    auto& s = *_impl->slots.at(slot);
    if(_impl->device.waitForFences(*s.fence, VK_TRUE, UINT64_MAX) != vk::Result::eSuccess) {
        throw std::runtime_error("waiting for the GPU failed");
    }
    _impl->device.resetFences(*s.fence);
}
