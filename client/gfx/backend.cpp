#include "client/gfx/backend.hpp"
#include "client/gfx/shader_cache.hpp"
#include <SDL3/SDL_vulkan.h>
#include <array>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits>
#include <map>
#include <span>
#include <stdexcept>
#include <vk_mem_alloc.h>
#include <volk.h>
namespace side2::ui {
namespace {
void check(VkResult r, const char *where) {
  if (r != VK_SUCCESS)
    throw std::runtime_error(std::string(where) + " (VkResult " +
                             std::to_string(r) + ")");
}
#define VK_TRY(call) check(call, #call)
constexpr uint32_t vert[] =
#include "quad_vert.inc"
    ;
constexpr uint32_t frag[] =
#include "quad_frag.inc"
    ;
constexpr uint32_t effect_vert[] =
#include "effect_vert.inc"
    ;
constexpr uint32_t copy_frag[] =
#include "copy_frag.inc"
    ;
struct Image {
  VkImage image{};
  VkImageView view{};
  VmaAllocation mem{};
};
struct Controls {
  float resolution[2], time{}, dt{};
  Rect cursor;
  std::array<float, 8> uniforms{};
};
struct EffectTarget {
  std::array<Image, 3> images{};
  VkDescriptorPool pool{};
  std::array<VkDescriptorSet, 4> sets{};
  VkRect2D area{};
  VkFormat format{};
  int last{};
  bool initialized{}, visible{};
  uint64_t ticks{};
  std::string path;
};
struct GpuImage {
  VkImage image{};
  VmaAllocation alloc{};
  VkImageView view{};
  VkDescriptorSet set{};
  uint64_t generation{};
  uint32_t w{}, h{};
};
struct Buffer {
  VkBuffer handle{};
  VmaAllocation memory{};
  void *mapped{};
  VkDeviceSize size{};
};
struct Swapchain {
  SDL_Window *window{};
  VkPipeline pipeline{};
  VkSurfaceKHR surface{};
  VkSwapchainKHR handle{};
  VkExtent2D extent{};
  VkFormat format{};
  std::vector<VkImage> images;
  std::vector<VkImageView> views;
  std::vector<VkSemaphore> finished;
  std::vector<EffectTarget> targets;
  bool stale = true;
};
void transition(VkCommandBuffer cmd, VkImage image, VkImageLayout from,
                VkImageLayout to, VkPipelineStageFlags src,
                VkPipelineStageFlags dst, VkAccessFlags read,
                VkAccessFlags write) {
  VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  b.oldLayout = from;
  b.newLayout = to;
  b.image = image;
  b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  b.srcAccessMask = read;
  b.dstAccessMask = write;
  vkCmdPipelineBarrier(cmd, src, dst, 0, 0, nullptr, 0, nullptr, 1, &b);
}
void write_png_rgba(const std::string &path, uint32_t w, uint32_t h,
                    const uint8_t *rgba) {
  auto put_be32 = [](std::vector<uint8_t> &v, uint32_t n) {
    v.push_back((n >> 24) & 0xFF);
    v.push_back((n >> 16) & 0xFF);
    v.push_back((n >> 8) & 0xFF);
    v.push_back(n & 0xFF);
  };
  auto crc32 = [](const uint8_t *data, size_t len) {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
      c ^= data[i];
      for (int k = 0; k < 8; ++k)
        c = (c >> 1) ^ (0xEDB88320u & (-(c & 1)));
    }
    return ~c;
  };
  auto add_chunk = [&](std::vector<uint8_t> &out, const char type[4],
                       const std::vector<uint8_t> &body) {
    put_be32(out, uint32_t(body.size()));
    size_t start = out.size();
    out.insert(out.end(), type, type + 4);
    out.insert(out.end(), body.begin(), body.end());
    put_be32(out, crc32(out.data() + start, out.size() - start));
  };
  size_t row_bytes = size_t(w) * 4 + 1;
  std::vector<uint8_t> raw;
  raw.reserve(row_bytes * h);
  for (uint32_t y = 0; y < h; ++y) {
    raw.push_back(0);
    const uint8_t *src = rgba + size_t(y) * w * 4;
    raw.insert(raw.end(), src, src + size_t(w) * 4);
  }
  uint32_t s1 = 1, s2 = 0;
  for (uint8_t b : raw) {
    s1 = (s1 + b) % 65521;
    s2 = (s2 + s1) % 65521;
  }
  std::vector<uint8_t> zlib;
  zlib.push_back(0x78);
  zlib.push_back(0x01);
  size_t off = 0;
  while (off < raw.size()) {
    uint16_t chunk = uint16_t(std::min<size_t>(65535, raw.size() - off));
    bool last = (off + chunk == raw.size());
    zlib.push_back(last ? 1 : 0);
    zlib.push_back(chunk & 0xFF);
    zlib.push_back((chunk >> 8) & 0xFF);
    uint16_t nlen = ~chunk;
    zlib.push_back(nlen & 0xFF);
    zlib.push_back((nlen >> 8) & 0xFF);
    zlib.insert(zlib.end(), raw.begin() + off, raw.begin() + off + chunk);
    off += chunk;
  }
  put_be32(zlib, (s2 << 16) | s1);

  std::vector<uint8_t> png = {137, 80, 78, 71, 13, 10, 26, 10};
  std::vector<uint8_t> ihdr;
  put_be32(ihdr, w);
  put_be32(ihdr, h);
  ihdr.insert(ihdr.end(), {8, 6, 0, 0, 0});
  add_chunk(png, "IHDR", ihdr);
  add_chunk(png, "IDAT", zlib);
  add_chunk(png, "IEND", {});
  std::ofstream out(path, std::ios::binary);
  out.write(reinterpret_cast<const char *>(png.data()), png.size());
}
} // namespace
struct GfxBackend::Impl {
  VkInstance instance{};
  VkPhysicalDevice physical{};
  VkDevice dev{};
  VkQueue queue{};
  uint32_t family{};
  VmaAllocator allocator{};
  std::map<SDL_WindowID, Swapchain> swaps;
  VkCommandPool pool{};
  VkCommandBuffer cmd{};
  VkFence fence{};
  VkSemaphore acquired{};
  static constexpr uint32_t max_gpu_images = 128;
  VkImage atlas{};
  VmaAllocation atlas_mem{};
  VkImageView atlas_view{};
  VkSampler sampler{};
  VkSampler image_sampler{};
  bool uploaded{};
  VkDescriptorSetLayout set_layout{};
  VkDescriptorPool descriptors{};
  VkDescriptorSet set{};
  VkPipelineLayout layout{};
  Buffer staging, image_staging, instances, readback, shot_buf;
  std::map<uint32_t, GpuImage> gpu_images;
  size_t shot_cap{};
  int sample_x = -1, sample_y = -1;
  bool readback_enabled{};
  std::string pending_screenshot;
  VkPipelineLayout effect_layout{};
  VkDescriptorSetLayout effect_set_layout{};
  ShaderCache shaders;
  struct CachedPipeline {
    unsigned revision{};
    VkPipeline handle{};
    std::string error;
  };
  std::map<std::pair<std::string, VkFormat>, CachedPipeline> effects;
  std::map<VkFormat, VkPipeline> copies;
  void init(SDL_Window *window) {
    auto &swap = swaps[SDL_GetWindowID(window)];
    swap.window = window;
    VK_TRY(volkInitialize());
    uint32_t n;
    auto exts = SDL_Vulkan_GetInstanceExtensions(&n);
    if (!exts)
      throw std::runtime_error(SDL_GetError());
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "SIDE2";
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ci.pApplicationInfo = &app;
    ci.enabledExtensionCount = n;
    ci.ppEnabledExtensionNames = exts;
    VK_TRY(vkCreateInstance(&ci, nullptr, &instance));
    volkLoadInstance(instance);
    if (!SDL_Vulkan_CreateSurface(window, instance, nullptr, &swap.surface))
      throw std::runtime_error(SDL_GetError());
    VK_TRY(vkEnumeratePhysicalDevices(instance, &n, nullptr));
    std::vector<VkPhysicalDevice> devices(n);
    VK_TRY(vkEnumeratePhysicalDevices(instance, &n, devices.data()));
    for (auto p : devices) {
      VkPhysicalDeviceProperties props;
      vkGetPhysicalDeviceProperties(p, &props);
      if (props.apiVersion < VK_API_VERSION_1_3)
        continue;
      VkPhysicalDeviceDynamicRenderingFeatures dyn{
          VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES};
      VkPhysicalDeviceFeatures2 features{
          VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &dyn};
      vkGetPhysicalDeviceFeatures2(p, &features);
      if (!dyn.dynamicRendering)
        continue;
      vkGetPhysicalDeviceQueueFamilyProperties(p, &n, nullptr);
      std::vector<VkQueueFamilyProperties> qs(n);
      vkGetPhysicalDeviceQueueFamilyProperties(p, &n, qs.data());
      for (unsigned i = 0; i < n; ++i) {
        VkBool32 ok{};
        VK_TRY(vkGetPhysicalDeviceSurfaceSupportKHR(p, i, swap.surface, &ok));
        if (ok && (qs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
          physical = p;
          family = i;
          break;
        }
      }
      if (physical) {
        std::fprintf(stderr, "Vulkan: %s (%s)\n", props.deviceName,
                     SDL_GetCurrentVideoDriver());
        break;
      }
    }
    if (!physical)
      throw std::runtime_error(
          "no presenting Vulkan 1.3 graphics queue with dynamic rendering");
    float priority = 1;
    VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qi.queueFamilyIndex = family;
    qi.queueCount = 1;
    qi.pQueuePriorities = &priority;
    VkPhysicalDeviceDynamicRenderingFeatures dyn{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES};
    dyn.dynamicRendering = VK_TRUE;
    const char *ext = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    VkDeviceCreateInfo dc{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &dyn};
    dc.queueCreateInfoCount = 1;
    dc.pQueueCreateInfos = &qi;
    dc.enabledExtensionCount = 1;
    dc.ppEnabledExtensionNames = &ext;
    VK_TRY(vkCreateDevice(physical, &dc, nullptr, &dev));
    volkLoadDevice(dev);
    vkGetDeviceQueue(dev, family, 0, &queue);
    VmaVulkanFunctions fn{};
    fn.vkGetInstanceProcAddr = vkGetInstanceProcAddr;
    fn.vkGetDeviceProcAddr = vkGetDeviceProcAddr;
    VmaAllocatorCreateInfo ac{};
    ac.physicalDevice = physical;
    ac.device = dev;
    ac.instance = instance;
    ac.vulkanApiVersion = VK_API_VERSION_1_3;
    ac.pVulkanFunctions = &fn;
    VK_TRY(vmaCreateAllocator(&ac, &allocator));
    VkCommandPoolCreateInfo pc{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pc.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pc.queueFamilyIndex = family;
    VK_TRY(vkCreateCommandPool(dev, &pc, nullptr, &pool));
    VkCommandBufferAllocateInfo ca{
        VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ca.commandPool = pool;
    ca.commandBufferCount = 1;
    VK_TRY(vkAllocateCommandBuffers(dev, &ca, &cmd));
    VkFenceCreateInfo fc{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    fc.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    VK_TRY(vkCreateFence(dev, &fc, nullptr, &fence));
    VkSemaphoreCreateInfo sc{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VK_TRY(vkCreateSemaphore(dev, &sc, nullptr, &acquired));
    init_atlas();
    init_effect_layout();
  }
  Buffer buffer(size_t size, VkBufferUsageFlags usage) {
    Buffer b{};
    b.size = size;
    VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    ci.size = size;
    ci.usage = usage;
    VmaAllocationCreateInfo ac{};
    ac.usage = VMA_MEMORY_USAGE_AUTO;
    ac.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
               VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VmaAllocationInfo ai;
    VK_TRY(vmaCreateBuffer(allocator, &ci, &ac, &b.handle, &b.memory, &ai));
    b.mapped = ai.pMappedData;
    return b;
  }
  VkImageView view(VkImage image, VkFormat format) {
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageView v;
    VK_TRY(vkCreateImageView(dev, &vi, nullptr, &v));
    return v;
  }
  void init_atlas() {
    constexpr int size = Font::atlas_size;
    staging = buffer(size * size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = VK_FORMAT_R8_UNORM;
    ci.extent = {size, size, 1};
    ci.mipLevels = ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    VmaAllocationCreateInfo ac{};
    ac.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    VK_TRY(vmaCreateImage(allocator, &ci, &ac, &atlas, &atlas_mem, nullptr));
    atlas_view = view(atlas, ci.format);
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    si.addressModeU = si.addressModeV = si.addressModeW =
        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    VK_TRY(vkCreateSampler(dev, &si, nullptr, &sampler));
    VkSamplerCreateInfo isi{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    isi.magFilter = isi.minFilter = VK_FILTER_LINEAR;
    isi.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    isi.addressModeU = isi.addressModeV = isi.addressModeW =
        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    VK_TRY(vkCreateSampler(dev, &isi, nullptr, &image_sampler));
    VkDescriptorSetLayoutBinding binding{
        0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
        VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo sl{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    sl.bindingCount = 1;
    sl.pBindings = &binding;
    VK_TRY(vkCreateDescriptorSetLayout(dev, &sl, nullptr, &set_layout));
    VkDescriptorPoolSize ps{binding.descriptorType, 1 + max_gpu_images};
    VkDescriptorPoolCreateInfo dp{
        VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dp.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    dp.maxSets = 1 + max_gpu_images;
    dp.poolSizeCount = 1;
    dp.pPoolSizes = &ps;
    VK_TRY(vkCreateDescriptorPool(dev, &dp, nullptr, &descriptors));
    VkDescriptorSetAllocateInfo sa{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    sa.descriptorPool = descriptors;
    sa.descriptorSetCount = 1;
    sa.pSetLayouts = &set_layout;
    VK_TRY(vkAllocateDescriptorSets(dev, &sa, &set));
    VkDescriptorImageInfo image{sampler, atlas_view,
                                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet wr{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    wr.dstSet = set;
    wr.descriptorCount = 1;
    wr.descriptorType = binding.descriptorType;
    wr.pImageInfo = &image;
    vkUpdateDescriptorSets(dev, 1, &wr, 0, nullptr);
    VkPushConstantRange push{VK_SHADER_STAGE_VERTEX_BIT, 0, 8};
    VkPipelineLayoutCreateInfo pl{
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 1;
    pl.pSetLayouts = &set_layout;
    pl.pushConstantRangeCount = 1;
    pl.pPushConstantRanges = &push;
    VK_TRY(vkCreatePipelineLayout(dev, &pl, nullptr, &layout));
  }
  VkPipeline make_pipeline(VkFormat format,
                           std::span<const uint32_t> pixel = frag,
                           bool post = false) {
    VkPipeline pipeline{};
    std::array<VkShaderModule, 2> modules{};
    std::array<VkPipelineShaderStageCreateInfo, 2> stages{};
    for (int i = 0; i < 2; ++i) {
      VkShaderModuleCreateInfo m{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
      m.codeSize = i      ? pixel.size_bytes()
                   : post ? sizeof(effect_vert)
                          : sizeof(vert);
      m.pCode = i ? pixel.data() : post ? effect_vert : vert;
      VK_TRY(vkCreateShaderModule(dev, &m, nullptr, &modules[i]));
      stages[i] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
      stages[i].module = modules[i];
      stages[i].stage =
          i ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
      stages[i].pName = "main";
    }
    VkVertexInputBindingDescription binding{0, sizeof(Quad),
                                            VK_VERTEX_INPUT_RATE_INSTANCE};
    VkVertexInputAttributeDescription attrs[] = {
        {0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(Quad, box)},
        {1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(Quad, uv)},
        {2, 0, VK_FORMAT_R32_UINT, offsetof(Quad, color)},
        {3, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(Quad, radius)},
        {4, 0, VK_FORMAT_R32G32_UINT, offsetof(Quad, secondary)},
        {5, 0, VK_FORMAT_R32_SFLOAT, offsetof(Quad, width)}};
    VkPipelineVertexInputStateCreateInfo vi{
        VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vi.vertexBindingDescriptionCount = post ? 0 : 1;
    vi.pVertexBindingDescriptions = &binding;
    vi.vertexAttributeDescriptionCount = post ? 0 : std::size(attrs);
    vi.pVertexAttributeDescriptions = attrs;
    VkPipelineInputAssemblyStateCreateInfo ia{
        VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    VkPipelineViewportStateCreateInfo vp{
        VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo ms{
        VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState blend{};
    blend.blendEnable = VK_TRUE;
    blend.srcColorBlendFactor =
        post ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_SRC_ALPHA;
    blend.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    blend.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    blend.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    blend.colorWriteMask = 15;
    VkPipelineColorBlendStateCreateInfo cb{
        VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 1;
    cb.pAttachments = &blend;
    VkDynamicState ds[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy{
        VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dy.dynamicStateCount = 2;
    dy.pDynamicStates = ds;
    VkPipelineRenderingCreateInfo ri{
        VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    ri.colorAttachmentCount = 1;
    ri.pColorAttachmentFormats = &format;
    VkGraphicsPipelineCreateInfo pi{
        VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &ri};
    pi.stageCount = 2;
    pi.pStages = stages.data();
    pi.pVertexInputState = &vi;
    pi.pInputAssemblyState = &ia;
    pi.pViewportState = &vp;
    pi.pRasterizationState = &rs;
    pi.pMultisampleState = &ms;
    pi.pColorBlendState = &cb;
    pi.pDynamicState = &dy;
    pi.layout = post ? effect_layout : layout;
    auto result =
        vkCreateGraphicsPipelines(dev, {}, 1, &pi, nullptr, &pipeline);
    for (auto m : modules)
      vkDestroyShaderModule(dev, m, nullptr);
    VK_TRY(result);
    return pipeline;
  }
  void clear_swap(Swapchain &swap) {
    for (auto v : swap.views)
      vkDestroyImageView(dev, v, nullptr);
    swap.views.clear();
    for (auto s : swap.finished)
      vkDestroySemaphore(dev, s, nullptr);
    swap.finished.clear();
    vkDestroySwapchainKHR(dev, swap.handle, nullptr);
    swap.handle = {};
  }
  bool rebuild(Swapchain &swap) {
    int w, h;
    SDL_GetWindowSizeInPixels(swap.window, &w, &h);
    if (w <= 0 || h <= 0 ||
        (SDL_GetWindowFlags(swap.window) & SDL_WINDOW_MINIMIZED))
      return false;
    VK_TRY(vkDeviceWaitIdle(dev));
    VkSurfaceCapabilitiesKHR caps;
    VK_TRY(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, swap.surface,
                                                     &caps));
    uint32_t n;
    VK_TRY(vkGetPhysicalDeviceSurfaceFormatsKHR(physical, swap.surface, &n,
                                                nullptr));
    if (!n)
      throw std::runtime_error("surface exposes no color format");
    std::vector<VkSurfaceFormatKHR> formats(n);
    VK_TRY(vkGetPhysicalDeviceSurfaceFormatsKHR(physical, swap.surface, &n,
                                                formats.data()));
    auto format = formats[0];
    for (auto f : formats)
      if (f.format == VK_FORMAT_B8G8R8A8_UNORM) {
        format = f;
        break;
      }
    swap.extent = caps.currentExtent;
    if (swap.extent.width == UINT32_MAX)
      swap.extent = {std::clamp(uint32_t(w), caps.minImageExtent.width,
                                caps.maxImageExtent.width),
                     std::clamp(uint32_t(h), caps.minImageExtent.height,
                                caps.maxImageExtent.height)};
    if (!swap.extent.width || !swap.extent.height)
      return false;
    clear_swap(swap);
    if (format.format != swap.format) {
      vkDestroyPipeline(dev, swap.pipeline, nullptr);
      swap.pipeline = {};
      swap.format = format.format;
      swap.pipeline = make_pipeline(swap.format);
    }
    VkSwapchainCreateInfoKHR ci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    ci.surface = swap.surface;
    ci.minImageCount = caps.minImageCount + 1;
    if (caps.maxImageCount)
      ci.minImageCount = std::min(ci.minImageCount, caps.maxImageCount);
    ci.imageFormat = format.format;
    ci.imageColorSpace = format.colorSpace;
    ci.imageExtent = swap.extent;
    ci.imageArrayLayers = 1;
    ci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (sample_x >= 0 || readback_enabled) {
      if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT))
        throw std::runtime_error("surface readback unsupported");
      ci.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    }
    ci.preTransform = caps.currentTransform;
    ci.compositeAlpha = VkCompositeAlphaFlagBitsKHR(
        caps.supportedCompositeAlpha & -caps.supportedCompositeAlpha);
    ci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    ci.clipped = VK_TRUE;
    VK_TRY(vkCreateSwapchainKHR(dev, &ci, nullptr, &swap.handle));
    VK_TRY(vkGetSwapchainImagesKHR(dev, swap.handle, &n, nullptr));
    swap.images.resize(n);
    VK_TRY(vkGetSwapchainImagesKHR(dev, swap.handle, &n, swap.images.data()));
    for (auto img : swap.images) {
      swap.views.push_back(view(img, swap.format));
      VkSemaphoreCreateInfo sc{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
      VkSemaphore s;
      VK_TRY(vkCreateSemaphore(dev, &sc, nullptr, &s));
      swap.finished.push_back(s);
    }
    swap.stale = false;
    return true;
  }
  void init_effect_layout() {
    VkDescriptorSetLayoutBinding bindings[2]{};
    for (unsigned i = 0; i < 2; ++i)
      bindings[i] = {i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
                     VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo sl{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    sl.bindingCount = 2;
    sl.pBindings = bindings;
    VK_TRY(vkCreateDescriptorSetLayout(dev, &sl, nullptr, &effect_set_layout));
    VkPushConstantRange push{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Controls)};
    VkPipelineLayoutCreateInfo pl{
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 1;
    pl.pSetLayouts = &effect_set_layout;
    pl.pushConstantRangeCount = 1;
    pl.pPushConstantRanges = &push;
    VK_TRY(vkCreatePipelineLayout(dev, &pl, nullptr, &effect_layout));
  }
  void release(EffectTarget &t) {
    vkDestroyDescriptorPool(dev, t.pool, nullptr);
    for (auto &im : t.images) {
      vkDestroyImageView(dev, im.view, nullptr);
      vmaDestroyImage(allocator, im.image, im.mem);
    }
    t = {};
  }
  void prepare_target(EffectTarget &t, VkRect2D area, VkFormat format,
                      const std::string &path) {
    if (t.pool && t.area.extent.width == area.extent.width &&
        t.area.extent.height == area.extent.height && t.format == format &&
        t.path == path) {
      t.area = area;
      return;
    }
    release(t);
    t.area = area;
    t.format = format;
    t.path = path;
    for (auto &im : t.images) {
      VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
      ci.imageType = VK_IMAGE_TYPE_2D;
      ci.format = format;
      ci.extent = {area.extent.width, area.extent.height, 1};
      ci.mipLevels = ci.arrayLayers = 1;
      ci.samples = VK_SAMPLE_COUNT_1_BIT;
      ci.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                 VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
      VmaAllocationCreateInfo ac{};
      ac.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
      VK_TRY(vmaCreateImage(allocator, &ci, &ac, &im.image, &im.mem, nullptr));
      im.view = view(im.image, format);
    }
    VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 8};
    VkDescriptorPoolCreateInfo dp{
        VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dp.maxSets = 4;
    dp.poolSizeCount = 1;
    dp.pPoolSizes = &ps;
    VK_TRY(vkCreateDescriptorPool(dev, &dp, nullptr, &t.pool));
    std::array<VkDescriptorSetLayout, 4> layouts;
    layouts.fill(effect_set_layout);
    VkDescriptorSetAllocateInfo sa{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    sa.descriptorPool = t.pool;
    sa.descriptorSetCount = 4;
    sa.pSetLayouts = layouts.data();
    VK_TRY(vkAllocateDescriptorSets(dev, &sa, t.sets.data()));
    for (int i = 0; i < 4; ++i) {
      // Filter set 0/1 samples source and opposite history. Copy set 2/3
      // samples the newly filtered result.
      int inputs[] = {i < 2 ? 0 : 1 + i % 2, 1 + (1 - i % 2)};
      for (unsigned b = 0; b < 2; ++b) {
        VkDescriptorImageInfo img{sampler, t.images[inputs[b]].view,
                                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkWriteDescriptorSet wr{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        wr.dstSet = t.sets[i];
        wr.dstBinding = b;
        wr.descriptorCount = 1;
        wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        wr.pImageInfo = &img;
        vkUpdateDescriptorSets(dev, 1, &wr, 0, nullptr);
      }
    }
    auto &prev = t.images[2];
    transition(cmd, prev.image, VK_IMAGE_LAYOUT_UNDEFINED,
               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
               VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
               VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkClearColorValue black{};
    VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cmd, prev.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                         &black, 1, &range);
    transition(cmd, prev.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
               VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
               VK_PIPELINE_STAGE_TRANSFER_BIT,
               VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
               VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
  }
  VkPipeline effect_pipeline(const ShaderScope &scope, VkFormat format,
                             int epoch, std::string &notice) {
    auto &source = shaders.get(scope.path, epoch);
    auto &entry = effects[{scope.path, format}];
    if (!source.diagnostic.empty())
      notice = source.diagnostic;
    if (source.revision != entry.revision) {
      try {
        auto p = make_pipeline(format, source.spirv, true);
        vkDestroyPipeline(dev, entry.handle, nullptr);
        entry.handle = p;
        entry.error.clear();
      } catch (const std::exception &e) {
        entry.error = e.what();
      }
      entry.revision = source.revision;
    }
    if (!entry.error.empty())
      notice = entry.error;
    return entry.handle ? entry.handle : copy_pipeline(format);
  }
  VkPipeline copy_pipeline(VkFormat format) {
    auto &p = copies[format];
    if (!p)
      p = make_pipeline(format, copy_frag, true);
    return p;
  }
  void begin_target(VkImageView view, VkExtent2D extent, bool desktop) {
    VkRenderingAttachmentInfo att{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    att.imageView = view;
    att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    if (desktop)
      att.clearValue.color = {{.045f, .055f, .065f, 1}};
    VkRenderingInfo render{VK_STRUCTURE_TYPE_RENDERING_INFO};
    render.renderArea.extent = extent;
    render.layerCount = 1;
    render.colorAttachmentCount = 1;
    render.pColorAttachments = &att;
    vkCmdBeginRendering(cmd, &render);
  }
  static VkRect2D clip_to(Rect r, VkRect2D area) {
    int x = std::clamp(int(std::floor(r.x)) - area.offset.x, 0,
                       int(area.extent.width)),
        y = std::clamp(int(std::floor(r.y)) - area.offset.y, 0,
                       int(area.extent.height));
    int ex = std::clamp(int(std::ceil(r.x + r.w)) - area.offset.x, x,
                        int(area.extent.width)),
        ey = std::clamp(int(std::ceil(r.y + r.h)) - area.offset.y, y,
                        int(area.extent.height));
    return {{x, y}, {unsigned(ex - x), unsigned(ey - y)}};
  }
  void destroy_gpu_image(GpuImage &g) {
    if (g.set && descriptors)
      vkFreeDescriptorSets(dev, descriptors, 1, &g.set);
    if (g.view)
      vkDestroyImageView(dev, g.view, nullptr);
    if (g.image && allocator)
      vmaDestroyImage(allocator, g.image, g.alloc);
    g = {};
  }
  void sync_images(const Scene &scene, ImageCache *images) {
    if (!images)
      return;
    for (uint32_t id : images->take_evicted()) {
      if (auto it = gpu_images.find(id); it != gpu_images.end()) {
        destroy_gpu_image(it->second);
        gpu_images.erase(it);
      }
    }
    struct PendingUpload {
      const DecodedImage *img{};
      VkDeviceSize offset{};
    };
    std::vector<PendingUpload> pending;
    std::map<uint32_t, bool> seen;
    VkDeviceSize total_bytes = 0;
    size_t new_allocs = 0;
    for (const auto &b : scene.batches) {
      if (!b.tex_id || seen.contains(b.tex_id))
        continue;
      seen[b.tex_id] = true;
      const DecodedImage *decoded = images->get(b.tex_id);
      if (!decoded || !decoded->width || !decoded->height)
        continue;
      const size_t expected =
          size_t(decoded->width) * size_t(decoded->height) * 4;
      if (decoded->rgba.size() != expected)
        continue;
      auto it = gpu_images.find(b.tex_id);
      if (it != gpu_images.end() &&
          it->second.generation == decoded->generation)
        continue;
      if (it == gpu_images.end()) {
        if (gpu_images.size() + new_allocs >= max_gpu_images)
          continue;
        ++new_allocs;
      }
      total_bytes = (total_bytes + 15u) & ~VkDeviceSize(15u);
      pending.push_back({decoded, total_bytes});
      total_bytes += VkDeviceSize(expected);
    }
    if (pending.empty())
      return;
    if (total_bytes > image_staging.size) {
      if (image_staging.handle)
        vmaDestroyBuffer(allocator, image_staging.handle, image_staging.memory);
      image_staging = {};
      image_staging = buffer(std::max<size_t>(262144, size_t(total_bytes)),
                             VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    }
    auto *dst = static_cast<uint8_t *>(image_staging.mapped);
    for (const auto &p : pending)
      std::memcpy(dst + p.offset, p.img->rgba.data(), p.img->rgba.size());
    VK_TRY(vmaFlushAllocation(allocator, image_staging.memory, 0, total_bytes));
    for (const auto &p : pending) {
      const DecodedImage &img = *p.img;
      GpuImage &gpu = gpu_images[img.id];
      if (gpu.view) {
        vkDestroyImageView(dev, gpu.view, nullptr);
        gpu.view = {};
      }
      if (gpu.image) {
        vmaDestroyImage(allocator, gpu.image, gpu.alloc);
        gpu.image = {};
        gpu.alloc = {};
      }
      VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
      ci.imageType = VK_IMAGE_TYPE_2D;
      ci.format = VK_FORMAT_R8G8B8A8_UNORM;
      ci.extent = {img.width, img.height, 1};
      ci.mipLevels = ci.arrayLayers = 1;
      ci.samples = VK_SAMPLE_COUNT_1_BIT;
      ci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
      VmaAllocationCreateInfo ac{};
      ac.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
      VK_TRY(
          vmaCreateImage(allocator, &ci, &ac, &gpu.image, &gpu.alloc, nullptr));
      gpu.view = view(gpu.image, ci.format);
      if (!gpu.set) {
        VkDescriptorSetAllocateInfo sa{
            VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        sa.descriptorPool = descriptors;
        sa.descriptorSetCount = 1;
        sa.pSetLayouts = &set_layout;
        VK_TRY(vkAllocateDescriptorSets(dev, &sa, &gpu.set));
      }
      VkDescriptorImageInfo di{image_sampler, gpu.view,
                               VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      VkWriteDescriptorSet wr{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
      wr.dstSet = gpu.set;
      wr.descriptorCount = 1;
      wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      wr.pImageInfo = &di;
      vkUpdateDescriptorSets(dev, 1, &wr, 0, nullptr);
      gpu.generation = img.generation;
      gpu.w = img.width;
      gpu.h = img.height;

      transition(cmd, gpu.image, VK_IMAGE_LAYOUT_UNDEFINED,
                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                 VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                 VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                 VK_ACCESS_TRANSFER_WRITE_BIT);
      VkBufferImageCopy copy{};
      copy.bufferOffset = p.offset;
      copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      copy.imageExtent = {img.width, img.height, 1};
      vkCmdCopyBufferToImage(cmd, image_staging.handle, gpu.image,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
      transition(cmd, gpu.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                 VK_PIPELINE_STAGE_TRANSFER_BIT,
                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                 VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    }
  }
  void quads(const Scene &scene, Swapchain &swap, VkRect2D area, uint32_t first,
             uint32_t end) {
    if (first >= end)
      return;
    VkViewport vp{-float(area.offset.x),
                  -float(area.offset.y),
                  float(swap.extent.width),
                  float(swap.extent.height),
                  0,
                  1};
    vkCmdSetViewport(cmd, 0, 1, &vp);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, swap.pipeline);
    VkDescriptorSet bound_set = set;
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1,
                            &bound_set, 0, nullptr);
    float size[] = {vp.width, vp.height};
    vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(size),
                       size);
    VkDeviceSize offset = 0;
    vkCmdBindVertexBuffers(cmd, 0, 1, &instances.handle, &offset);
    for (auto &b : scene.batches) {
      uint32_t from = std::max(first, b.first),
               to = std::min(end, b.first + b.count);
      if (to <= from)
        continue;
      auto sc = clip_to(b.clip, area);
      if (!sc.extent.width || !sc.extent.height)
        continue;
      VkDescriptorSet target = set;
      if (b.tex_id) {
        auto it = gpu_images.find(b.tex_id);
        if (it == gpu_images.end() || !it->second.set)
          continue;
        target = it->second.set;
      }
      if (target != bound_set) {
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0,
                                1, &target, 0, nullptr);
        bound_set = target;
      }
      vkCmdSetScissor(cmd, 0, 1, &sc);
      vkCmdDraw(cmd, 4, to - from, 0, from);
    }
  }
  void triangle(VkPipeline pipeline, VkDescriptorSet descriptors,
                const Controls &pc, VkViewport vp, VkRect2D sc) {
    if (!sc.extent.width || !sc.extent.height)
      return;
    vkCmdSetViewport(cmd, 0, 1, &vp);
    vkCmdSetScissor(cmd, 0, 1, &sc);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, effect_layout,
                            0, 1, &descriptors, 0, nullptr);
    vkCmdPushConstants(cmd, effect_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                       sizeof(pc), &pc);
    vkCmdDraw(cmd, 3, 1, 0, 0);
  }
  void paint_layer(Scene &scene, Swapchain &swap, int parent,
                   VkImageView target, VkRect2D area) {
    begin_target(target, area.extent, parent < 0);
    uint32_t first = parent < 0 ? 0 : scene.effects[parent].begin;
    for (size_t i = 0; i < scene.effects.size(); ++i) {
      auto &child = scene.effects[i];
      if (child.parent != parent)
        continue;
      quads(scene, swap, area, first, child.begin);
      first = child.end;
      auto &t = swap.targets[i];
      if (!t.visible)
        continue;
      auto &r = t.area;
      Rect bounds{float(r.offset.x), float(r.offset.y), float(r.extent.width),
                  float(r.extent.height)};
      VkViewport vp{bounds.x - area.offset.x,
                    bounds.y - area.offset.y,
                    bounds.w,
                    bounds.h,
                    0,
                    1};
      triangle(copy_pipeline(swap.format), t.sets[2 + t.last], {}, vp,
               clip_to(bounds, area));
    }
    quads(scene, swap, area, first,
          parent < 0 ? scene.quads.size() : scene.effects[parent].end);
    vkCmdEndRendering(cmd);
  }
  void attachment(Image &im, bool ready) {
    transition(cmd, im.image,
               ready ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                     : VK_IMAGE_LAYOUT_UNDEFINED,
               VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
               VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
               VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
               ready ? VK_ACCESS_SHADER_READ_BIT : 0,
               VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
  }
  void sampled(Image &im) {
    transition(cmd, im.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
               VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
               VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
               VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
               VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
  }
  void record_scene(Scene &scene, Swapchain &swap, unsigned index) {
    while (swap.targets.size() > scene.effects.size()) {
      release(swap.targets.back());
      swap.targets.pop_back();
    }
    swap.targets.resize(scene.effects.size());
    VkRect2D window{{}, swap.extent};
    for (int i = int(scene.effects.size()) - 1; i >= 0; --i) {
      auto &scope = scene.effects[i];
      auto &t = swap.targets[i];
      auto area = clip_to(scope.area, window);
      if (!area.extent.width || !area.extent.height) {
        t.visible = false;
        continue;
      }
      prepare_target(t, area, swap.format, scope.path);
      t.visible = true;
      attachment(t.images[0], t.initialized);
      paint_layer(scene, swap, i, t.images[0].view, area);
      sampled(t.images[0]);
      int next = t.initialized ? 1 - t.last : 0;
      auto &result = t.images[next + 1];
      attachment(result, t.initialized);
      begin_target(result.view, area.extent, false);
      float w = area.extent.width, h = area.extent.height;
      auto now = SDL_GetTicksNS();
      Controls pc{{w, h},
                  float(now / 1e9),
                  t.initialized ? float((now - t.ticks) / 1e9) : 0,
                  scope.cursor,
                  scope.uniforms};
      triangle(
          effect_pipeline(scope, swap.format, scene.epoch, scene.diagnostic),
          t.sets[next], pc, {0, 0, w, h, 0, 1}, {{}, area.extent});
      vkCmdEndRendering(cmd);
      sampled(result);
      t.initialized = true;
      t.ticks = now;
      t.last = next;
    }
    paint_layer(scene, swap, -1, swap.views[index], window);
  }
  bool draw(Swapchain &swap, Scene &scene, Font &font, ImageCache *images) {
    if (swap.stale && !rebuild(swap))
      return false;
    VK_TRY(vkWaitForFences(dev, 1, &fence, VK_TRUE, UINT64_MAX));
    uint32_t index{};
    auto result = vkAcquireNextImageKHR(dev, swap.handle, UINT64_MAX, acquired,
                                        {}, &index);
    if (result == VK_ERROR_OUT_OF_DATE_KHR) {
      swap.stale = true;
      return false;
    }
    if (result == VK_SUBOPTIMAL_KHR)
      swap.stale = true;
    else
      VK_TRY(result);
    size_t bytes = scene.quads.size() * sizeof(Quad);
    if (bytes > instances.size) {
      vmaDestroyBuffer(allocator, instances.handle, instances.memory);
      instances = {};
      instances = buffer(std::max<size_t>(65536, bytes * 2),
                         VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
    }
    if (bytes) {
      std::memcpy(instances.mapped, scene.quads.data(), bytes);
      VK_TRY(vmaFlushAllocation(allocator, instances.memory, 0, bytes));
    }
    VK_TRY(vkResetCommandBuffer(cmd, 0));
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    VK_TRY(vkBeginCommandBuffer(cmd, &bi));
    if (font.dirty) {
      int y0 = uploaded ? std::clamp(font.dirty_y_min, 0, Font::atlas_size - 1) : 0;
      int y1 = uploaded ? std::clamp(font.dirty_y_max, y0 + 1, Font::atlas_size)
                        : Font::atlas_size;
      size_t row_off = size_t(y0) * Font::atlas_size;
      size_t copy_bytes = size_t(y1 - y0) * Font::atlas_size;
      std::memcpy(static_cast<uint8_t *>(staging.mapped) + row_off,
                  font.pixels.data() + row_off, copy_bytes);
      VK_TRY(vmaFlushAllocation(allocator, staging.memory, row_off, copy_bytes));
      transition(cmd, atlas,
                 uploaded ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                          : VK_IMAGE_LAYOUT_UNDEFINED,
                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                 VK_PIPELINE_STAGE_TRANSFER_BIT,
                 uploaded ? VK_ACCESS_SHADER_READ_BIT : 0,
                 VK_ACCESS_TRANSFER_WRITE_BIT);
      VkBufferImageCopy copy{};
      copy.bufferOffset = row_off;
      copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      copy.imageOffset = {0, y0, 0};
      copy.imageExtent = {Font::atlas_size, uint32_t(y1 - y0), 1};
      vkCmdCopyBufferToImage(cmd, staging.handle, atlas,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
      transition(cmd, atlas, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                 VK_PIPELINE_STAGE_TRANSFER_BIT,
                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                 VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
      uploaded = true;
      font.dirty = false;
      font.dirty_y_min = Font::atlas_size;
      font.dirty_y_max = 0;
    }
    sync_images(scene, images);
    transition(cmd, swap.images[index], VK_IMAGE_LAYOUT_UNDEFINED,
               VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
               VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
               VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0,
               VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
    record_scene(scene, swap, index);
    bool take_shot = !pending_screenshot.empty();
    size_t shot_bytes = size_t(swap.extent.width) * swap.extent.height * 4;
    if (sample_x >= 0 || take_shot) {
      if (sample_x >= 0 && !readback.handle)
        readback = buffer(4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
      if (take_shot && shot_cap < shot_bytes) {
        if (shot_buf.handle)
          vmaDestroyBuffer(allocator, shot_buf.handle, shot_buf.memory);
        shot_buf = buffer(shot_bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        shot_cap = shot_bytes;
      }
      transition(
          cmd, swap.images[index], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
          VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
          VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
          VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
          VK_ACCESS_TRANSFER_READ_BIT);
      if (sample_x >= 0) {
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {1, 1, 1};
        copy.imageOffset = {std::clamp(sample_x, 0, int(swap.extent.width) - 1),
                            std::clamp(sample_y, 0, int(swap.extent.height) - 1),
                            0};
        vkCmdCopyImageToBuffer(cmd, swap.images[index],
                               VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               readback.handle, 1, &copy);
      }
      if (take_shot) {
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {swap.extent.width, swap.extent.height, 1};
        vkCmdCopyImageToBuffer(cmd, swap.images[index],
                               VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               shot_buf.handle, 1, &copy);
      }
      transition(
          cmd, swap.images[index], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
          VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_PIPELINE_STAGE_TRANSFER_BIT,
          VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, VK_ACCESS_TRANSFER_READ_BIT, 0);
    } else
      transition(cmd, swap.images[index],
                 VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                 VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                 VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, 0);
    VK_TRY(vkEndCommandBuffer(cmd));
    auto done = swap.finished[index];
    VkPipelineStageFlags wait = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &acquired;
    si.pWaitDstStageMask = &wait;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &done;
    VK_TRY(vkResetFences(dev, 1, &fence));
    VK_TRY(vkQueueSubmit(queue, 1, &si, fence));
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &done;
    pi.swapchainCount = 1;
    pi.pSwapchains = &swap.handle;
    pi.pImageIndices = &index;
    result = vkQueuePresentKHR(queue, &pi);
    if (result == VK_SUBOPTIMAL_KHR || result == VK_ERROR_OUT_OF_DATE_KHR)
      swap.stale = true;
    else
      VK_TRY(result);
    if (sample_x >= 0 || take_shot) {
      VK_TRY(vkWaitForFences(dev, 1, &fence, VK_TRUE, UINT64_MAX));
      if (sample_x >= 0) {
        VK_TRY(vmaInvalidateAllocation(allocator, readback.memory, 0, 4));
        auto *bytes = static_cast<unsigned char *>(readback.mapped);
        std::printf("sample=%02x%02x%02x%02x\n", bytes[0], bytes[1], bytes[2],
                    bytes[3]);
      }
      if (take_shot) {
        VK_TRY(
            vmaInvalidateAllocation(allocator, shot_buf.memory, 0, shot_bytes));
        auto *src = static_cast<const uint8_t *>(shot_buf.mapped);
        bool is_bgra = (swap.format == VK_FORMAT_B8G8R8A8_UNORM ||
                        swap.format == VK_FORMAT_B8G8R8A8_SRGB);
        std::vector<uint8_t> rgba(shot_bytes);
        for (size_t i = 0; i < shot_bytes; i += 4) {
          rgba[i + 0] = is_bgra ? src[i + 2] : src[i + 0];
          rgba[i + 1] = src[i + 1];
          rgba[i + 2] = is_bgra ? src[i + 0] : src[i + 2];
          rgba[i + 3] = 255;
        }
        write_png_rgba(pending_screenshot, swap.extent.width,
                       swap.extent.height, rgba.data());
        pending_screenshot.clear();
      }
    }
    return true;
  }
  void destroy(Swapchain &swap) {
    if (dev) {
      for (auto &t : swap.targets)
        release(t);
      clear_swap(swap);
      vkDestroyPipeline(dev, swap.pipeline, nullptr);
    }
    if (swap.surface)
      SDL_Vulkan_DestroySurface(instance, swap.surface, nullptr);
  }
  ~Impl() {
    if (dev) {
      vkDeviceWaitIdle(dev);
      for (auto &[id, swap] : swaps)
        destroy(swap);
      for (auto &[key, p] : effects)
        vkDestroyPipeline(dev, p.handle, nullptr);
      for (auto &[format, p] : copies)
        vkDestroyPipeline(dev, p, nullptr);
      for (auto &[id, gi] : gpu_images)
        destroy_gpu_image(gi);
      gpu_images.clear();
      vkDestroyPipelineLayout(dev, effect_layout, nullptr);
      vkDestroyDescriptorSetLayout(dev, effect_set_layout, nullptr);
      vkDestroyPipelineLayout(dev, layout, nullptr);
      vkDestroyDescriptorPool(dev, descriptors, nullptr);
      vkDestroyDescriptorSetLayout(dev, set_layout, nullptr);
      vkDestroySampler(dev, image_sampler, nullptr);
      vkDestroySampler(dev, sampler, nullptr);
      vkDestroyImageView(dev, atlas_view, nullptr);
      if (allocator) {
        vmaDestroyImage(allocator, atlas, atlas_mem);
        vmaDestroyBuffer(allocator, shot_buf.handle, shot_buf.memory);
        vmaDestroyBuffer(allocator, readback.handle, readback.memory);
        vmaDestroyBuffer(allocator, instances.handle, instances.memory);
        vmaDestroyBuffer(allocator, image_staging.handle, image_staging.memory);
        vmaDestroyBuffer(allocator, staging.handle, staging.memory);
        vmaDestroyAllocator(allocator);
      }
      vkDestroySemaphore(dev, acquired, nullptr);
      vkDestroyFence(dev, fence, nullptr);
      vkDestroyCommandPool(dev, pool, nullptr);
      vkDestroyDevice(dev, nullptr);
    }
    if (!dev)
      for (auto &[id, swap] : swaps)
        destroy(swap);
    if (instance)
      vkDestroyInstance(instance, nullptr);
  }
};
GfxBackend::GfxBackend(SDL_Window *w) : impl(std::make_unique<Impl>()) {
  impl->init(w);
}
GfxBackend::~GfxBackend() = default;
void GfxBackend::add_window(SDL_Window *w) {
  auto id = SDL_GetWindowID(w);
  auto &target = impl->swaps[id];
  target.window = w;
  try {
    if (!SDL_Vulkan_CreateSurface(w, impl->instance, nullptr, &target.surface))
      throw std::runtime_error(SDL_GetError());
    VkBool32 present{};
    VK_TRY(vkGetPhysicalDeviceSurfaceSupportKHR(impl->physical, impl->family,
                                                target.surface, &present));
    if (!present)
      throw std::runtime_error("device cannot present to this surface");
  } catch (...) {
    impl->destroy(target);
    impl->swaps.erase(id);
    throw;
  }
}
void GfxBackend::destroy_window(SDL_WindowID id) {
  VK_TRY(vkDeviceWaitIdle(impl->dev));
  impl->destroy(impl->swaps.at(id));
  impl->swaps.erase(id);
}
void GfxBackend::sample_pixel(int x, int y) {
  impl->sample_x = x;
  impl->sample_y = y;
}
void GfxBackend::enable_readback() { impl->readback_enabled = true; }
void GfxBackend::request_screenshot(std::string path) {
  impl->readback_enabled = true;
  impl->pending_screenshot = std::move(path);
}
void GfxBackend::resize(SDL_WindowID id) { impl->swaps.at(id).stale = true; }
bool GfxBackend::present(SDL_WindowID id, Scene &s, Font &f,
                         ImageCache *images) {
  return impl->draw(impl->swaps.at(id), s, f, images);
}
} // namespace side2::ui
