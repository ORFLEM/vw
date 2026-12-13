#include "vw/renderer.hpp"
#include "vw/text.hpp"
#include "dmabuf_device.hpp"

#include <charconv>
#if defined(__linux__)
#include <sys/sysmacros.h>
#endif

#include <vulkan/vulkan.h>

#include <array>
#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <limits>
#if defined(VW_ENABLE_SOFTWARE_FALLBACK)
#include <sys/mman.h>
#endif
#include <stdexcept>
#include <span>
#include <string>
#include <vector>
#include <unordered_map>
#include <unistd.h>

#include "vws.hpp"

namespace vw {
namespace {

alignas(4) constexpr std::uint8_t rounded_rect_vws[] = {
#embed "shaders/rounded_rect.vws"
};
alignas(4) constexpr std::uint8_t raster_vws[] = {
#embed "shaders/raster.vws"
};

std::span<const std::uint8_t> builtin_shader(std::string_view name) {
  if (name == "rounded_rect") return rounded_rect_vws;
  if (name == "raster") return raster_vws;
  return {};
}

void check(VkResult result, const char* operation) {
  if (result != VK_SUCCESS) {
    throw std::runtime_error(std::string(operation) + " failed (Vulkan error " +
                             std::to_string(result) + ")");
  }
}

constexpr std::array<const char*, 4> dmabuf_extensions{
    VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
    VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
    VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME};

bool supports_linear_export(VkPhysicalDevice device) {
  constexpr std::uint64_t linear = 0;
  const VkPhysicalDeviceImageDrmFormatModifierInfoEXT modifier{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT,
      nullptr, linear, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
  const VkPhysicalDeviceExternalImageFormatInfo external{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,
      &modifier, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
  const VkPhysicalDeviceImageFormatInfo2 image{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, &external,
      VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
      VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, 0};
  VkExternalImageFormatProperties caps{VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES,
                                        nullptr, {}};
  VkImageFormatProperties2 properties{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, &caps, {}};
  return vkGetPhysicalDeviceImageFormatProperties2(device, &image, &properties) == VK_SUCCESS &&
      (caps.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT);
}

struct DeviceChoice {
  VkPhysicalDevice device;
  std::uint32_t queue;
  VkPhysicalDeviceProperties properties;
  bool compositor_match;
};

DeviceChoice choose_device(std::span<const VkPhysicalDevice> devices) {
  const char* configured = std::getenv("VW_DEVICE");
  const std::string_view requested = configured ? configured : "";
  std::size_t requested_index = 0;
  const auto [end, index_error] = std::from_chars(
      requested.data(), requested.data() + requested.size(), requested_index);
  const bool by_index = !requested.empty() &&
      index_error == std::errc{} && end == requested.data() + requested.size();
  const auto preferred = requested.empty() ? detail::compositor_drm_device() : std::nullopt;
  std::optional<DeviceChoice> best;
  int best_rank = -1;
  std::size_t matches = 0;
  for (std::size_t i = 0; i < devices.size(); ++i) {
    const auto device = devices[i];
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(device, &properties);
    if (!requested.empty() && (by_index ? i != requested_index
        : std::string_view(properties.deviceName).find(requested) == std::string_view::npos)) continue;

    const bool cpu = properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
#if !defined(VW_ENABLE_SOFTWARE_FALLBACK)
    if (cpu) continue;
#endif
    std::uint32_t count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(device, &count, nullptr);
    std::vector<VkQueueFamilyProperties> families(count);
    vkGetPhysicalDeviceQueueFamilyProperties(device, &count, families.data());
    std::uint32_t queue = 0;
    for (; queue < count; ++queue)
      if (families[queue].queueCount && (families[queue].queueFlags & VK_QUEUE_COMPUTE_BIT)) break;
    if (queue == count) continue;

    bool same = false;
    if (!cpu) {
      std::uint32_t count_extensions = 0;
      if (vkEnumerateDeviceExtensionProperties(device, nullptr, &count_extensions, nullptr) != VK_SUCCESS)
        continue;
      std::vector<VkExtensionProperties> extensions(count_extensions);
      if (vkEnumerateDeviceExtensionProperties(device, nullptr, &count_extensions, extensions.data()) != VK_SUCCESS)
        continue;
      extensions.resize(count_extensions);
      const auto has = [&](std::string_view name) {
        return std::ranges::any_of(extensions, [&](const auto& ext) { return name == ext.extensionName; });
      };
      if (!std::ranges::all_of(dmabuf_extensions, has) || !supports_linear_export(device)) continue;
      if (preferred && has(VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME)) {
        VkPhysicalDeviceDrmPropertiesEXT drm{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT,
                                             nullptr, 0, 0, 0, 0, 0, 0};
        VkPhysicalDeviceProperties2 queried{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &drm, {}};
        vkGetPhysicalDeviceProperties2(device, &queried);
        // Feedback may name either the primary node or render node.
        const auto node_matches = [&](bool present, std::int64_t major_id, std::int64_t minor_id) {
          return present && major_id >= 0 && minor_id >= 0 &&
              *preferred == makedev(static_cast<unsigned>(major_id), static_cast<unsigned>(minor_id));
        };
        same = node_matches(drm.hasPrimary, drm.primaryMajor, drm.primaryMinor) ||
               node_matches(drm.hasRender, drm.renderMajor, drm.renderMinor);
      }
    }
    ++matches;
    const int rank = cpu ? 0 : (same ? 2 : 1);
    if (rank > best_rank) {
      best.emplace(DeviceChoice{device, queue, properties, same});
      best_rank = rank;
    }
  }
  if (!by_index && !requested.empty() && matches > 1)
    throw std::runtime_error("VW_DEVICE matches multiple Vulkan devices; use a zero-based index");
  if (best) return *best;
  if (!requested.empty())
    throw std::runtime_error("VW_DEVICE did not select a usable Vulkan device");
  throw std::runtime_error("no Vulkan device can export a linear DMA-BUF; "
                           "software Vulkan requires a build with VW_ENABLE_SOFTWARE_FALLBACK");
}

struct LoadedShader {
  std::vector<std::uint32_t> spirv;
  std::uint16_t flags = 0;
};

// A .vws file, or plain SPIR-V for compatibility. Plain SPIR-V says nothing
// about what it reads, so it is assumed to read everything.
LoadedShader load_shader(std::span<const std::uint8_t> bytes, const std::string& origin) {
  if (vws::is_vws(bytes)) {
    try {
      vws::Shader shader = vws::decode(bytes);
      return {std::move(shader.spirv), shader.flags};
    } catch (const std::exception& error) {
      throw std::runtime_error(origin + ": " + error.what());
    }
  }
  if (vws::is_spirv(bytes)) {
    LoadedShader shader{std::vector<std::uint32_t>(bytes.size() / 4),
                        static_cast<std::uint16_t>(vws::reads_backdrop | vws::reads_data)};
    std::memcpy(shader.spirv.data(), bytes.data(), bytes.size());
    return shader;
  }
  throw std::runtime_error(origin + ": not a .vws or SPIR-V shader (compile it with vw-shaderc)");
}

LoadedShader load_shader_file(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  if (!input) throw std::runtime_error("could not open shader " + path.string());
  const std::vector<std::uint8_t> bytes{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
  return load_shader(bytes, path.string());
}

// The embedded copy, unless VW_SHADER_DIR holds a newer one to try out.
LoadedShader load_builtin(std::string_view name) {
  if (const char* directory = std::getenv("VW_SHADER_DIR"); directory != nullptr && *directory != '\0') {
    const auto path = std::filesystem::path(directory) / (std::string(name) + ".vws");
    std::error_code error;
    if (std::filesystem::exists(path, error)) return load_shader_file(path);
  }
  const std::span<const std::uint8_t> embedded = builtin_shader(name);
  if (embedded.empty()) throw std::runtime_error("vw was built without its " + std::string(name) + " shader");
  return load_shader(embedded, "built-in " + std::string(name));
}

std::uint32_t memory_type(VkPhysicalDevice physical_device, std::uint32_t allowed,
                          VkMemoryPropertyFlags required) {
  VkPhysicalDeviceMemoryProperties properties{};
  vkGetPhysicalDeviceMemoryProperties(physical_device, &properties);
  for (std::uint32_t index = 0; index < properties.memoryTypeCount; ++index) {
    if ((allowed & (1U << index)) != 0U &&
        (properties.memoryTypes[index].propertyFlags & required) == required) {
      return index;
    }
  }
  throw std::runtime_error("no compatible Vulkan memory type");
}

// The Vulkan and DRM formats for a colour depth.
VkFormat vulkan_format(ColorDepth depth) {
  switch (depth) {
    case ColorDepth::bits10: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case ColorDepth::bits16: return VK_FORMAT_R16G16B16A16_UNORM;
    default: return VK_FORMAT_R8G8B8A8_UNORM;
  }
}

std::uint32_t drm_format(ColorDepth depth) {
  switch (depth) {
    case ColorDepth::bits10: return 0x30334241U;  // AB30
    case ColorDepth::bits16: return 0x38344241U;  // AB48
    default: return 0x34324241U;                  // AB24
  }
}

// Shaders declare their storage images rgba8. For a deeper target the
// SPIR-V is retargeted: every Rgba8 image format becomes Rgb10A2 or Rgba16,
// which needs the StorageImageExtendedFormats capability.
std::vector<std::uint32_t> retarget(std::vector<std::uint32_t> code, ColorDepth depth) {
  if (depth == ColorDepth::bits8 || code.size() < 5) return code;
  constexpr std::uint32_t op_capability = 17, op_type_image = 25;
  constexpr std::uint32_t format_rgba8 = 4, format_rgba16 = 10, format_rgb10a2 = 11;
  constexpr std::uint32_t extended_formats = 49;
  const std::uint32_t format = depth == ColorDepth::bits10 ? format_rgb10a2 : format_rgba16;
  bool patched = false, declared = false;
  for (std::size_t i = 5; i < code.size();) {
    const std::uint32_t count = code[i] >> 16U;
    const std::uint32_t opcode = code[i] & 0xFFFFU;
    if (count == 0 || i + count > code.size()) break;
    if (opcode == op_capability && count >= 2 && code[i + 1] == extended_formats) declared = true;
    if (opcode == op_type_image && count >= 9 && code[i + 8] == format_rgba8) {
      code[i + 8] = format;
      patched = true;
    }
    i += count;
  }
  if (patched && !declared) code.insert(code.begin() + 5, {2U << 16U | op_capability, extended_formats});
  return code;
}

std::size_t depth_index(ColorDepth depth) { return static_cast<std::size_t>(depth); }

// Where compiled GLSL is kept between runs: $XDG_CACHE_HOME/vw/shaders.
std::filesystem::path shader_cache_directory() {
  if (const char* cache = std::getenv("XDG_CACHE_HOME"); cache != nullptr && *cache != '\0')
    return std::filesystem::path(cache) / "vw/shaders";
  if (const char* home = std::getenv("HOME"); home != nullptr && *home != '\0')
    return std::filesystem::path(home) / ".cache/vw/shaders";
  return std::filesystem::temp_directory_path() / "vw-shaders";
}

// A .vws or SPIR-V file as it is; GLSL source compiled through vw-shaderc's
// code, reusing the cached .vws while it is newer than the source.
LoadedShader load_or_compile(const std::string& path, std::filesystem::file_time_type modified) {
  std::ifstream input(path, std::ios::binary);
  if (!input) throw std::runtime_error("could not open shader " + path);
  const std::vector<std::uint8_t> bytes{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
  if (!vws::is_glsl(bytes)) return load_shader(bytes, path);

  const std::string absolute = std::filesystem::absolute(path).string();
  const std::filesystem::path cached =
      shader_cache_directory() / std::format("{:016x}.vws", std::hash<std::string>{}(absolute));
  std::error_code error;
  const auto cached_time = std::filesystem::last_write_time(cached, error);
  if (!error && cached_time >= modified) {
    try {
      return load_shader_file(cached);
    } catch (const std::exception&) {
      // A torn or stale cache entry: compile again below.
    }
  }
  const vws::Shader shader = vws::compile(path);
  std::filesystem::create_directories(cached.parent_path(), error);
  if (!error) {
    const auto encoded = vws::encode(shader);
    const std::filesystem::path temporary = cached.string() + std::format(".{}.tmp", getpid());
    std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
    output.write(reinterpret_cast<const char*>(encoded.data()), static_cast<std::streamsize>(encoded.size()));
    output.close();
    if (output) std::filesystem::rename(temporary, cached, error);
    else std::filesystem::remove(temporary, error);
  }
  return {shader.spirv, shader.flags};
}

// Seconds since vw started drawing: vw_time() in shaders.
float shader_time() {
  static const auto start = std::chrono::steady_clock::now();
  return std::chrono::duration<float>(std::chrono::steady_clock::now() - start).count();
}

// Named images a rectangle's shader passes can have (shader.glsl's vw_targets).
constexpr std::uint32_t pass_images = 8;

// A pass image's size: the rectangle grown by its padding on every side.
std::array<std::uint32_t, 2> pass_extent(const Rectangle& rectangle) {
  const float padding = std::ceil(rectangle.target_padding);
  return {static_cast<std::uint32_t>(std::ceil(rectangle.width) + padding * 2),
          static_cast<std::uint32_t>(std::ceil(rectangle.height) + padding * 2)};
}

// Whether a rectangle's passes use named images.
bool uses_pass_images(const Rectangle& rectangle) {
  return std::ranges::any_of(rectangle.shader_passes,
                             [](const ShaderPass& pass) { return !pass.output.empty() || !pass.inputs.empty(); });
}

// Its image names, in order of first use: their indices in vw_targets.
std::vector<std::string> pass_image_names(const Rectangle& rectangle) {
  std::vector<std::string> names;
  const auto note = [&](const std::string& name) {
    if (!name.empty() && std::ranges::find(names, name) == names.end()) names.push_back(name);
  };
  for (const ShaderPass& pass : rectangle.shader_passes) {
    for (const std::string& input : pass.inputs) note(input);
    note(pass.output);
  }
  return names;
}

struct PushConstants {
  std::array<float, 4> bounds;
  std::array<float, 4> params;
  std::array<float, 4> color;
  std::array<float, 4> color2;
  std::array<float, 4> border_color;
  std::array<float, 4> clip;
  std::array<float, 4> clip_params;
  std::array<float, 4> shader_params;
};

struct RasterPushConstants {
  std::array<float, 4> bounds;
  std::array<float, 4> source_info;
  std::array<float, 4> tint;
  std::array<float, 4> clip;
  std::array<float, 4> params;
  std::array<float, 4> effect;
  std::array<float, 4> colorize;
  std::array<float, 4> source;
};
static_assert(sizeof(RasterPushConstants) <= sizeof(PushConstants), "raster constants outgrow the push range");

}  // namespace

struct Renderer::State {
  VkInstance instance = VK_NULL_HANDLE;
  VkPhysicalDevice physical_device = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  bool shared_memory = false;
  VkQueue queue = VK_NULL_HANDLE;
  std::uint32_t queue_family = 0;
  VkCommandPool command_pool = VK_NULL_HANDLE;
  VkDescriptorSetLayout descriptor_layout = VK_NULL_HANDLE;
  VkPipelineLayout pipeline_layout = VK_NULL_HANDLE;
  // Built-in pipelines for each colour depth, made on first use.
  std::array<VkPipeline, 3> pipelines{};
  std::array<VkPipeline, 3> raster_pipelines{};
  bool extended_formats = false;
  struct ShaderPipeline {
    VkPipeline pipeline = VK_NULL_HANDLE;
    std::filesystem::file_time_type modified;
    std::uint16_t flags = 0;
    // False for the plain rectangle pipeline standing in for a broken shader.
    bool owned = true;
  };
  std::array<std::unordered_map<std::string, ShaderPipeline>, 3> custom_pipelines;

  VkPipeline make_pipeline(const std::vector<std::uint32_t>& spirv, ColorDepth depth) {
    const std::vector<std::uint32_t> code = retarget(spirv, depth);
    const VkShaderModuleCreateInfo shader_info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        nullptr, 0, code.size() * sizeof(std::uint32_t), code.data()};
    VkShaderModule shader = VK_NULL_HANDLE;
    check(vkCreateShaderModule(device, &shader_info, nullptr, &shader), "vkCreateShaderModule");
    const VkPipelineShaderStageCreateInfo stage{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, shader, "main", nullptr};
    const VkComputePipelineCreateInfo info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        nullptr, 0, stage, pipeline_layout, VK_NULL_HANDLE, 0};
    VkPipeline created = VK_NULL_HANDLE;
    const VkResult result = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &created);
    vkDestroyShaderModule(device, shader, nullptr);
    check(result, "vkCreateComputePipelines");
    return created;
  }

  VkPipeline rectangle_builtin(ColorDepth depth) {
    VkPipeline& slot = pipelines[depth_index(depth)];
    if (slot == VK_NULL_HANDLE) slot = make_pipeline(load_builtin("rounded_rect").spirv, depth);
    return slot;
  }

  VkPipeline raster_builtin(ColorDepth depth) {
    VkPipeline& slot = raster_pipelines[depth_index(depth)];
    if (slot == VK_NULL_HANDLE) slot = make_pipeline(load_builtin("raster").spirv, depth);
    return slot;
  }

  // Whether this GPU can draw into and export the depth's format.
  void require(ColorDepth depth) {
    if (depth == ColorDepth::bits8) return;
    const char* name = depth == ColorDepth::bits10 ? "10-bit" : "16-bit";
    if (!extended_formats)
      throw std::runtime_error(std::string("the GPU cannot draw ") + name +
                               " surfaces (no shaderStorageImageExtendedFormats)");
    VkDrmFormatModifierPropertiesListEXT modifiers{VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT,
                                                   nullptr, 0, nullptr};
    VkFormatProperties2 properties{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, &modifiers, {}};
    vkGetPhysicalDeviceFormatProperties2(physical_device, vulkan_format(depth), &properties);
    std::vector<VkDrmFormatModifierPropertiesEXT> list(modifiers.drmFormatModifierCount);
    modifiers.pDrmFormatModifierProperties = list.data();
    vkGetPhysicalDeviceFormatProperties2(physical_device, vulkan_format(depth), &properties);
    for (const auto& entry : list)
      if (entry.drmFormatModifier == 0 && (entry.drmFormatModifierTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0)
        return;
    throw std::runtime_error(std::string("the GPU cannot write ") + name + " images it can share with the compositor");
  }

  // A custom shader's pipeline and what it reads; rebuilt when the file
  // changes. GLSL source is compiled on first use. A shader that does not
  // load is reported once per version of the file and drawn as a plain
  // rectangle, so a typo while editing does not take the surface down.
  ShaderPipeline rectangle_pipeline(const std::string& path, ColorDepth depth) {
    if (path.empty()) return {rectangle_builtin(depth), {}, 0, false};
    auto& custom = custom_pipelines[depth_index(depth)];
    std::error_code error;
    const auto modified = std::filesystem::last_write_time(path, error);
    const auto found = custom.find(path);
    if (found != custom.end() && (error || found->second.modified == modified))
      return found->second;
    LoadedShader loaded;
    try {
      if (error) throw std::runtime_error("could not open shader " + path);
      loaded = load_or_compile(path, modified);
    } catch (const std::exception& failure) {
      std::cerr << "vw: " << failure.what() << '\n';
      if (found != custom.end() && found->second.owned)
        vkDestroyPipeline(device, found->second.pipeline, nullptr);
      custom[path] = ShaderPipeline{rectangle_builtin(depth), modified, 0, false};
      return custom[path];
    }
    const VkPipeline created = make_pipeline(loaded.spirv, depth);
    if (found != custom.end() && found->second.owned)
      vkDestroyPipeline(device, found->second.pipeline, nullptr);
    custom[path] = ShaderPipeline{created, modified, loaded.flags, true};
    return custom[path];
  }

  State() {
    const VkApplicationInfo application{VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "vw", 1,
                                        "vw", 1, VK_API_VERSION_1_1};
    const VkInstanceCreateInfo instance_info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0,
                                              &application, 0, nullptr, 0, nullptr};
    check(vkCreateInstance(&instance_info, nullptr, &instance), "vkCreateInstance");

    std::uint32_t physical_count = 0;
    check(vkEnumeratePhysicalDevices(instance, &physical_count, nullptr),
          "vkEnumeratePhysicalDevices");
    if (physical_count == 0) throw std::runtime_error("no Vulkan device found");
    std::vector<VkPhysicalDevice> physical_devices(physical_count);
    check(vkEnumeratePhysicalDevices(instance, &physical_count, physical_devices.data()),
          "vkEnumeratePhysicalDevices");
    physical_devices.resize(physical_count);
    const auto chosen = choose_device(physical_devices);
    physical_device = chosen.device;
    queue_family = chosen.queue;
    std::cerr << "vw: Vulkan device: " << chosen.properties.deviceName
              << (chosen.compositor_match ? " (compositor DRM match)" : "") << '\n';
    if (physical_device == VK_NULL_HANDLE) throw std::runtime_error("no Vulkan compute queue found");

#if defined(VW_ENABLE_SOFTWARE_FALLBACK)
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(physical_device, &properties);
    shared_memory = properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
    if (shared_memory)
      std::cerr << "vw: " << properties.deviceName << " (wl_shm presentation)\n";
#endif

    constexpr float priority = 1.0F;
    const VkDeviceQueueCreateInfo queue_info{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr,
                                              0, queue_family, 1, &priority};
    const std::array<const char*, 4> extensions{
        VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
        VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
        VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME};
    // Deeper surfaces write rgb10_a2 and rgba16 storage images.
    VkPhysicalDeviceFeatures supported{};
    vkGetPhysicalDeviceFeatures(physical_device, &supported);
    VkPhysicalDeviceFeatures enabled{};
    enabled.shaderStorageImageExtendedFormats = supported.shaderStorageImageExtendedFormats;
    extended_formats = supported.shaderStorageImageExtendedFormats == VK_TRUE;
    const VkDeviceCreateInfo device_info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, nullptr, 0, 1,
                                          &queue_info, 0, nullptr,
                                          shared_memory ? 0U : static_cast<std::uint32_t>(extensions.size()),
                                          shared_memory ? nullptr : extensions.data(), &enabled};
    check(vkCreateDevice(physical_device, &device_info, nullptr, &device), "vkCreateDevice");
    vkGetDeviceQueue(device, queue_family, 0, &queue);

    const VkCommandPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr,
                                             VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                             queue_family};
    check(vkCreateCommandPool(device, &pool_info, nullptr, &command_pool),
          "vkCreateCommandPool");

    // 3 and 4: shader passes' named images, and the one a pass writes.
    const std::array<VkDescriptorSetLayoutBinding, 5> bindings{{
        {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, pass_images, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}}};
    const VkDescriptorSetLayoutCreateInfo descriptor_info{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, bindings.size(),
        bindings.data()};
    check(vkCreateDescriptorSetLayout(device, &descriptor_info, nullptr, &descriptor_layout),
          "vkCreateDescriptorSetLayout");

    const VkPushConstantRange push_range{VK_SHADER_STAGE_COMPUTE_BIT, 0,
                                         sizeof(PushConstants)};
    const VkPipelineLayoutCreateInfo layout_info{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                                  nullptr, 0, 1, &descriptor_layout, 1,
                                                  &push_range};
    check(vkCreatePipelineLayout(device, &layout_info, nullptr, &pipeline_layout),
          "vkCreatePipelineLayout");

    rectangle_builtin(ColorDepth::bits8);
    raster_builtin(ColorDepth::bits8);
  }

  ~State() {
    if (device != VK_NULL_HANDLE) vkDeviceWaitIdle(device);
    for (const auto& custom : custom_pipelines)
      for (const auto& [path, entry] : custom)
        if (entry.owned) vkDestroyPipeline(device, entry.pipeline, nullptr);
    for (VkPipeline built : pipelines)
      if (built != VK_NULL_HANDLE) vkDestroyPipeline(device, built, nullptr);
    for (VkPipeline built : raster_pipelines)
      if (built != VK_NULL_HANDLE) vkDestroyPipeline(device, built, nullptr);
    if (pipeline_layout != VK_NULL_HANDLE) vkDestroyPipelineLayout(device, pipeline_layout, nullptr);
    if (descriptor_layout != VK_NULL_HANDLE)
      vkDestroyDescriptorSetLayout(device, descriptor_layout, nullptr);
    if (command_pool != VK_NULL_HANDLE) vkDestroyCommandPool(device, command_pool, nullptr);
    if (device != VK_NULL_HANDLE) vkDestroyDevice(device, nullptr);
    if (instance != VK_NULL_HANDLE) vkDestroyInstance(instance, nullptr);
  }
};

Renderer::Renderer() : state_(new State) {}
Renderer::~Renderer() { delete state_; }

bool Renderer::uses_shared_memory() const noexcept { return state_->shared_memory; }

Frame Renderer::render(const Scene& scene) const {
  VkImage image = VK_NULL_HANDLE;
  VkDeviceMemory image_memory = VK_NULL_HANDLE;
  VkImageView image_view = VK_NULL_HANDLE;
  VkImage backdrop = VK_NULL_HANDLE;
  VkDeviceMemory backdrop_memory = VK_NULL_HANDLE;
  VkImageView backdrop_view = VK_NULL_HANDLE;
  // What each rectangle runs: its shader (or plain fill), then its passes.
  // Only steps that sample the backdrop (binding 2) pay for the full-surface
  // copy, taken right before them so they see the steps before.
  struct Step {
    VkPipeline pipeline = VK_NULL_HANDLE;
    bool reads_backdrop = false;
    // shader_passes index, or -1 for the rectangle's own shader.
    std::ptrdiff_t pass = -1;
    // The named image it writes (index), or -1 for the surface.
    int output = -1;
  };
  std::vector<std::vector<Step>> rectangle_steps;
  // One time for every shader in the frame, so they move together.
  const float time = shader_time();
  const ColorDepth depth = state_->shared_memory ? ColorDepth::bits8 : scene.color_depth;
  const std::uint64_t readback_size = std::uint64_t(scene.width) * scene.height * 4;
  if (state_->shared_memory && (readback_size == 0 || readback_size > std::numeric_limits<std::int32_t>::max()))
    throw std::runtime_error("wl_shm frame exceeds supported size");
  state_->require(depth);
  const VkFormat format = vulkan_format(depth);
  const VkPipeline plain_pipeline = state_->rectangle_builtin(depth);
  const VkPipeline raster_pipeline = state_->raster_builtin(depth);
  rectangle_steps.reserve(scene.rectangles.size());
  bool needs_backdrop = false;
  // The named images are shared by every rectangle in turn: as large as
  // the largest needs.
  std::array<std::uint32_t, 2> pass_size{1, 1};
  std::vector<std::vector<std::string>> image_names(scene.rectangles.size());
  for (const Rectangle& rectangle : scene.rectangles) {
    auto& steps = rectangle_steps.emplace_back();
    if (!rectangle.visible) continue;
    if (uses_pass_images(rectangle)) {
      image_names[rectangle_steps.size() - 1] = pass_image_names(rectangle);
      const auto extent = pass_extent(rectangle);
      pass_size = {std::max(pass_size[0], extent[0]), std::max(pass_size[1], extent[1])};
    }
    const auto shader = state_->rectangle_pipeline(rectangle.shader, depth);
    steps.push_back({shader.pipeline, (shader.flags & vws::reads_backdrop) != 0, -1});
    for (std::size_t pass = 0; pass < rectangle.shader_passes.size(); ++pass) {
      const auto loaded = state_->rectangle_pipeline(rectangle.shader_passes[pass].shader, depth);
      // A pass that failed to load is left out rather than filling again.
      if (!loaded.owned) continue;
      const std::string& output = rectangle.shader_passes[pass].output;
      const auto& names = image_names[rectangle_steps.size() - 1];
      const int image = output.empty() ? -1 : static_cast<int>(std::ranges::find(names, output) - names.begin());
      steps.push_back({loaded.pipeline, (loaded.flags & vws::reads_backdrop) != 0,
                       static_cast<std::ptrdiff_t>(pass), image});
    }
    for (const Step& step : steps) needs_backdrop = needs_backdrop || step.reads_backdrop;
  }
  // The snapshot image exists only when some shader samples it; otherwise
  // binding 2 just aliases the target and is never read.
  // The named images, then the one a pass writes (copied into its image).
  std::array<VkImage, pass_images + 1> pass_image{};
  std::array<VkDeviceMemory, pass_images + 1> pass_memory{};
  std::array<VkImageView, pass_images + 1> pass_view{};
  VkBuffer readback = VK_NULL_HANDLE;
  VkDeviceMemory readback_memory = VK_NULL_HANDLE;
  VkBuffer raster_buffer = VK_NULL_HANDLE;
  VkDeviceMemory raster_memory = VK_NULL_HANDLE;
  VkDescriptorPool descriptor_pool = VK_NULL_HANDLE;
  VkCommandBuffer command = VK_NULL_HANDLE;

  const auto cleanup = [&] {
    if (command != VK_NULL_HANDLE)
      vkFreeCommandBuffers(state_->device, state_->command_pool, 1, &command);
    if (descriptor_pool != VK_NULL_HANDLE)
      vkDestroyDescriptorPool(state_->device, descriptor_pool, nullptr);
    for (std::size_t index = 0; index < pass_image.size(); ++index) {
      if (pass_view[index] != VK_NULL_HANDLE) vkDestroyImageView(state_->device, pass_view[index], nullptr);
      if (pass_image[index] != VK_NULL_HANDLE) vkDestroyImage(state_->device, pass_image[index], nullptr);
      if (pass_memory[index] != VK_NULL_HANDLE) vkFreeMemory(state_->device, pass_memory[index], nullptr);
    }
    if (readback != VK_NULL_HANDLE) vkDestroyBuffer(state_->device, readback, nullptr);
    if (readback_memory != VK_NULL_HANDLE) vkFreeMemory(state_->device, readback_memory, nullptr);
    if (raster_buffer != VK_NULL_HANDLE) vkDestroyBuffer(state_->device, raster_buffer, nullptr);
    if (raster_memory != VK_NULL_HANDLE) vkFreeMemory(state_->device, raster_memory, nullptr);
    if (backdrop_view != VK_NULL_HANDLE) vkDestroyImageView(state_->device, backdrop_view, nullptr);
    if (backdrop != VK_NULL_HANDLE) vkDestroyImage(state_->device, backdrop, nullptr);
    if (backdrop_memory != VK_NULL_HANDLE) vkFreeMemory(state_->device, backdrop_memory, nullptr);
    if (image_view != VK_NULL_HANDLE) vkDestroyImageView(state_->device, image_view, nullptr);
    if (image != VK_NULL_HANDLE) vkDestroyImage(state_->device, image, nullptr);
    if (image_memory != VK_NULL_HANDLE) vkFreeMemory(state_->device, image_memory, nullptr);
  };

  try {
    constexpr std::uint64_t drm_format_mod_linear = 0;
    const VkImageDrmFormatModifierListCreateInfoEXT modifier_info{
        VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT, nullptr, 1,
        &drm_format_mod_linear};
    const VkExternalMemoryImageCreateInfo external_image{
        VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, &modifier_info,
        VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    const VkImageCreateInfo image_info{
        VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, state_->shared_memory ? nullptr : &external_image, 0, VK_IMAGE_TYPE_2D,
        format, {scene.width, scene.height, 1}, 1, 1,
        VK_SAMPLE_COUNT_1_BIT, state_->shared_memory ? VK_IMAGE_TILING_OPTIMAL : VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        VK_SHARING_MODE_EXCLUSIVE, 0, nullptr, VK_IMAGE_LAYOUT_UNDEFINED};
    check(vkCreateImage(state_->device, &image_info, nullptr, &image), "vkCreateImage");
    VkMemoryRequirements requirements{};
    vkGetImageMemoryRequirements(state_->device, image, &requirements);
    const VkExportMemoryAllocateInfo export_info{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
        nullptr, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    const VkMemoryAllocateInfo image_allocation{
        VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, state_->shared_memory ? nullptr : &export_info, requirements.size,
        memory_type(state_->physical_device, requirements.memoryTypeBits,
                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    check(vkAllocateMemory(state_->device, &image_allocation, nullptr, &image_memory),
          "vkAllocateMemory(image)");
    check(vkBindImageMemory(state_->device, image, image_memory, 0), "vkBindImageMemory");

    const VkImageViewCreateInfo view_info{
        VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0, image, VK_IMAGE_VIEW_TYPE_2D,
        format, {}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    check(vkCreateImageView(state_->device, &view_info, nullptr, &image_view),
           "vkCreateImageView");

    if (state_->shared_memory) {
      const VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0,
          readback_size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
      check(vkCreateBuffer(state_->device, &info, nullptr, &readback), "vkCreateBuffer(wl_shm)");
      vkGetBufferMemoryRequirements(state_->device, readback, &requirements);
      const VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr,
          requirements.size, memory_type(state_->physical_device, requirements.memoryTypeBits,
              VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
      check(vkAllocateMemory(state_->device, &allocation, nullptr, &readback_memory), "vkAllocateMemory(wl_shm)");
      check(vkBindBufferMemory(state_->device, readback, readback_memory, 0), "vkBindBufferMemory(wl_shm)");
    }
    if (needs_backdrop) {
      VkImageCreateInfo info = image_info;
      info.pNext = nullptr;
      info.tiling = VK_IMAGE_TILING_OPTIMAL;
      info.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
      check(vkCreateImage(state_->device, &info, nullptr, &backdrop), "vkCreateImage(backdrop)");
      vkGetImageMemoryRequirements(state_->device, backdrop, &requirements);
      const VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr,
          requirements.size, memory_type(state_->physical_device, requirements.memoryTypeBits,
                                         VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
      check(vkAllocateMemory(state_->device, &allocation, nullptr, &backdrop_memory), "vkAllocateMemory(backdrop)");
      check(vkBindImageMemory(state_->device, backdrop, backdrop_memory, 0), "vkBindImageMemory(backdrop)");
      VkImageViewCreateInfo view = view_info;
      view.image = backdrop;
      check(vkCreateImageView(state_->device, &view, nullptr, &backdrop_view), "vkCreateImageView(backdrop)");
    }

    // Float images for shader passes; one pixel each when no pass has any,
    // so bindings 3 and 4 always hold something.
    for (std::size_t index = 0; index < pass_image.size(); ++index) {
      const VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, nullptr, 0, VK_IMAGE_TYPE_2D,
          VK_FORMAT_R32G32B32A32_SFLOAT, {pass_size[0], pass_size[1], 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT,
          VK_IMAGE_TILING_OPTIMAL,
          VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
          VK_SHARING_MODE_EXCLUSIVE, 0, nullptr, VK_IMAGE_LAYOUT_UNDEFINED};
      check(vkCreateImage(state_->device, &info, nullptr, &pass_image[index]), "vkCreateImage(pass)");
      vkGetImageMemoryRequirements(state_->device, pass_image[index], &requirements);
      const VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, requirements.size,
          memory_type(state_->physical_device, requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
      check(vkAllocateMemory(state_->device, &allocation, nullptr, &pass_memory[index]), "vkAllocateMemory(pass)");
      check(vkBindImageMemory(state_->device, pass_image[index], pass_memory[index], 0), "vkBindImageMemory(pass)");
      const VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0, pass_image[index],
          VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R32G32B32A32_SFLOAT, {}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
      check(vkCreateImageView(state_->device, &view, nullptr, &pass_view[index]), "vkCreateImageView(pass)");
    }

    // Where each raster lands, in whole pixels, and the pixels it shows there:
    // text between pixels uses its copy rasterized at that offset.
    std::vector<std::array<float, 2>> raster_positions(scene.rasters.size());
    std::vector<Pixels> raster_sources(scene.rasters.size());
    std::vector<DeepPixels> deep_sources(scene.rasters.size());
    for (std::size_t index = 0; index < scene.rasters.size(); ++index) {
      const Raster& raster = scene.rasters[index];
      const Rectangle& carrier = scene.rectangles.at(raster.carrier);
      raster_sources[index] = raster.rgba;
      deep_sources[index] = raster.rgba16;
      if (raster.shifted) {
        const auto place = [](float value, int& quarter) {
          const float whole = std::floor(value);
          quarter = static_cast<int>(std::lround((value - whole) * 4.0F));
          if (quarter == 4) return quarter = 0, whole + 1.0F;
          return whole;
        };
        int quarter_x = 0;
        int quarter_y = 0;
        raster_positions[index] = {place(carrier.x, quarter_x), place(carrier.y, quarter_y)};
        if (quarter_x != 0 || quarter_y != 0)
          raster_sources[index] = shifted_text(*raster.shifted, quarter_x, quarter_y);
      } else if (raster.pixel_snap) {
        raster_positions[index] = {std::round(carrier.x), std::round(carrier.y)};
      } else {
        raster_positions[index] = {carrier.x, carrier.y};
      }
    }
    // Each raster's pixels in turn: one word a pixel, or two for sixteen-bit
    // pixels (red and green, then blue and alpha).
    std::vector<std::uint32_t> raster_pixels;
    std::vector<std::uint32_t> raster_offsets(scene.rasters.size());
    for (std::size_t index = 0; index < scene.rasters.size(); ++index) {
      raster_offsets[index] = static_cast<std::uint32_t>(raster_pixels.size());
      if (const DeepPixels& deep = deep_sources[index]; deep && !scene.rasters[index].shifted) {
        raster_pixels.reserve(raster_pixels.size() + deep->size() * 2);
        for (const std::uint64_t pixel : *deep) {
          raster_pixels.push_back(static_cast<std::uint32_t>(pixel));
          raster_pixels.push_back(static_cast<std::uint32_t>(pixel >> 32U));
        }
      } else if (const Pixels& pixels = raster_sources[index]) {
        raster_pixels.insert(raster_pixels.end(), pixels->begin(), pixels->end());
      }
    }
    // Custom shader data follows the pixels in the same buffer; the shader
    // finds it through clip_params.y (offset) and .z (count).
    // Each pass's data follows its rectangle's, in pass order.
    std::vector<std::uint32_t> data_offsets(scene.rectangles.size(), 0);
    std::vector<std::vector<std::uint32_t>> pass_offsets(scene.rectangles.size());
    const auto append_data = [&](const std::vector<float>& data) {
      const auto offset = static_cast<std::uint32_t>(raster_pixels.size());
      for (float value : data) raster_pixels.push_back(std::bit_cast<std::uint32_t>(value));
      return offset;
    };
    for (std::size_t index = 0; index < scene.rectangles.size(); ++index) {
      const Rectangle& rectangle = scene.rectangles[index];
      if (!rectangle.shader.empty() && !rectangle.shader_data.empty())
        data_offsets[index] = append_data(rectangle.shader_data);
      const auto& names = image_names[index];
      for (const ShaderPass& pass : rectangle.shader_passes) {
        if (names.empty()) {
          pass_offsets[index].push_back(pass.data.empty() ? 0 : append_data(pass.data));
          continue;
        }
        // After its data: padding, image size, input count, input images
        // (shader.glsl's vw_pass_word).
        const auto extent = pass_extent(rectangle);
        std::vector<float> words = pass.data;
        words.push_back(std::ceil(rectangle.target_padding));
        words.push_back(static_cast<float>(extent[0]));
        words.push_back(static_cast<float>(extent[1]));
        words.push_back(static_cast<float>(pass.inputs.size()));
        for (const std::string& input : pass.inputs)
          words.push_back(static_cast<float>(std::ranges::find(names, input) - names.begin()));
        pass_offsets[index].push_back(append_data(words));
      }
    }
    // Image masks follow them; the raster shader finds its own through the
    // spare fourth components of its effect and colorize constants.
    std::vector<std::uint32_t> mask_offsets(scene.rasters.size(), 0);
    for (std::size_t index = 0; index < scene.rasters.size(); ++index) {
      if (scene.rasters[index].mask.empty()) continue;
      mask_offsets[index] = static_cast<std::uint32_t>(raster_pixels.size());
      for (float value : scene.rasters[index].mask) raster_pixels.push_back(std::bit_cast<std::uint32_t>(value));
    }
    if (raster_pixels.empty()) raster_pixels.push_back(0);
    const VkDeviceSize raster_bytes = raster_pixels.size() * sizeof(std::uint32_t);
    const VkBufferCreateInfo raster_info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0,
        raster_bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
    check(vkCreateBuffer(state_->device, &raster_info, nullptr, &raster_buffer),
          "vkCreateBuffer(raster)");
    vkGetBufferMemoryRequirements(state_->device, raster_buffer, &requirements);
    const VkMemoryAllocateInfo raster_allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr,
        requirements.size, memory_type(state_->physical_device, requirements.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    check(vkAllocateMemory(state_->device, &raster_allocation, nullptr, &raster_memory),
          "vkAllocateMemory(raster)");
    check(vkBindBufferMemory(state_->device, raster_buffer, raster_memory, 0),
          "vkBindBufferMemory(raster)");
    void* raster_mapping = nullptr;
    check(vkMapMemory(state_->device, raster_memory, 0, raster_bytes, 0, &raster_mapping),
          "vkMapMemory(raster)");
    std::memcpy(raster_mapping, raster_pixels.data(), static_cast<std::size_t>(raster_bytes));
    vkUnmapMemory(state_->device, raster_memory);

    const std::array<VkDescriptorPoolSize, 2> pool_sizes{{
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2 + pass_images + 1}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}}};
    const VkDescriptorPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                                nullptr, 0, 1, pool_sizes.size(), pool_sizes.data()};
    check(vkCreateDescriptorPool(state_->device, &pool_info, nullptr, &descriptor_pool),
          "vkCreateDescriptorPool");
    const VkDescriptorSetAllocateInfo descriptor_allocation{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, descriptor_pool, 1,
        &state_->descriptor_layout};
    VkDescriptorSet descriptor = VK_NULL_HANDLE;
    check(vkAllocateDescriptorSets(state_->device, &descriptor_allocation, &descriptor),
          "vkAllocateDescriptorSets");
    const VkDescriptorImageInfo descriptor_image{VK_NULL_HANDLE, image_view,
                                                  VK_IMAGE_LAYOUT_GENERAL};
    const VkDescriptorBufferInfo descriptor_buffer{raster_buffer, 0, raster_bytes};
    const VkDescriptorImageInfo descriptor_backdrop{VK_NULL_HANDLE,
        needs_backdrop ? backdrop_view : image_view, VK_IMAGE_LAYOUT_GENERAL};
    std::array<VkDescriptorImageInfo, pass_images> descriptor_targets{};
    for (std::size_t index = 0; index < pass_images; ++index)
      descriptor_targets[index] = {VK_NULL_HANDLE, pass_view[index], VK_IMAGE_LAYOUT_GENERAL};
    const VkDescriptorImageInfo descriptor_output{VK_NULL_HANDLE, pass_view[pass_images], VK_IMAGE_LAYOUT_GENERAL};
    const std::array<VkWriteDescriptorSet, 5> writes{{
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descriptor, 0, 0, 1,
         VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &descriptor_image, nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descriptor, 1, 0, 1,
          VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &descriptor_buffer, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descriptor, 2, 0, 1,
          VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &descriptor_backdrop, nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descriptor, 3, 0, pass_images,
          VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, descriptor_targets.data(), nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descriptor, 4, 0, 1,
          VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &descriptor_output, nullptr, nullptr}}};
    vkUpdateDescriptorSets(state_->device, writes.size(), writes.data(), 0, nullptr);

    const VkCommandBufferAllocateInfo command_allocation{
        VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, state_->command_pool,
        VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    check(vkAllocateCommandBuffers(state_->device, &command_allocation, &command),
          "vkAllocateCommandBuffers");
    const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                         VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
    check(vkBeginCommandBuffer(command, &begin), "vkBeginCommandBuffer");

    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0,
                                  VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED,
                                  VK_QUEUE_FAMILY_IGNORED, image,
                                  {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    const VkClearColorValue clear{{0.0F, 0.0F, 0.0F, 0.0F}};
    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(command, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1, &range);
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                         &barrier);
    // The pass images start cleared, in the general layout shaders use.
    {
      std::array<VkImageMemoryBarrier, pass_images + 1> to_clear{};
      for (std::size_t index = 0; index < to_clear.size(); ++index) {
        to_clear[index] = barrier;
        to_clear[index].image = pass_image[index];
        to_clear[index].srcAccessMask = 0;
        to_clear[index].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        to_clear[index].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        to_clear[index].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
      }
      vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
                           0, nullptr, to_clear.size(), to_clear.data());
      for (VkImage pass : pass_image)
        vkCmdClearColorImage(command, pass, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1, &range);
      for (auto& entry : to_clear) {
        entry.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        entry.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        entry.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        entry.newLayout = VK_IMAGE_LAYOUT_GENERAL;
      }
      vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr,
                           0, nullptr, to_clear.size(), to_clear.data());
    }

    // Copies what a pass wrote into its named image.
    const auto store_pass = [&](int output, std::array<std::uint32_t, 2> extent) {
      std::array<VkImageMemoryBarrier, 2> copies{{barrier, barrier}};
      copies[0].image = pass_image[pass_images];
      copies[0].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
      copies[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
      copies[0].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
      copies[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
      copies[1].image = pass_image[static_cast<std::size_t>(output)];
      copies[1].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
      copies[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      copies[1].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
      copies[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
      vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
                           0, nullptr, copies.size(), copies.data());
      const VkImageCopy region{{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0},
          {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {extent[0], extent[1], 1}};
      vkCmdCopyImage(command, copies[0].image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, copies[1].image,
                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
      copies[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
      copies[0].dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
      copies[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      copies[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
      for (auto& copy : copies) {
        copy.oldLayout = copy.newLayout;
        copy.newLayout = VK_IMAGE_LAYOUT_GENERAL;
      }
      vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr,
                           0, nullptr, copies.size(), copies.data());
    };

    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, state_->pipeline_layout, 0,
                             1, &descriptor, 0, nullptr);
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, plain_pipeline);
    bool backdrop_initialized = false;
    // Text and images draw in scene order: each raster right after the
    // rectangle that carries it, so a later panel covers earlier text.
    std::vector<std::vector<std::size_t>> carried(scene.rectangles.size());
    for (std::size_t raster_index = 0; raster_index < scene.rasters.size(); ++raster_index)
      carried.at(scene.rasters[raster_index].carrier).push_back(raster_index);
    const auto draw_raster = [&](std::size_t raster_index) {
      const Raster& raster = scene.rasters[raster_index];
      const Rectangle& carrier = scene.rectangles.at(raster.carrier);
      if (!carrier.raster_visible) return;
      vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, raster_pipeline);
      const auto [raster_x, raster_y] = raster_positions[raster_index];
      // Buffer offsets travel as their bits: floats would round past 2^24.
      const bool deep = deep_sources[raster_index] && !raster.shifted;
      const RasterPushConstants push{
          {raster_x, raster_y, carrier.width, carrier.height},
          {std::bit_cast<float>(raster_offsets[raster_index]), static_cast<float>(raster.width),
            static_cast<float>(raster.height), raster.use_tint ? 1.0F : 0.0F},
          carrier.color, carrier.clip,
           {carrier.radius, carrier.clip_radius, carrier.color[3],
            deep ? 2.0F : raster.alpha_mask ? 1.0F : 0.0F},
          {raster.effect.saturation, raster.effect.hue_rotate * 3.14159265F / 180.0F, raster.effect.colorize_amount,
           static_cast<float>(raster.mask.size() / 2)},
          {raster.effect.colorize[0], raster.effect.colorize[1], raster.effect.colorize[2],
           std::bit_cast<float>(mask_offsets[raster_index])},
          raster.source};
      vkCmdPushConstants(command, state_->pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                         sizeof(push), &push);
      vkCmdDispatch(command,
                    (static_cast<std::uint32_t>(std::ceil(carrier.width)) + 7) / 8,
                    (static_cast<std::uint32_t>(std::ceil(carrier.height)) + 7) / 8, 1);
      barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
      barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
      vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                           &barrier);
    };
    // Copies the surface as drawn so far into the backdrop image.
    const auto snapshot = [&] {
      std::array<VkImageMemoryBarrier, 2> copies{{barrier, barrier}};
      copies[0].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
      copies[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
      copies[0].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
      copies[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
      copies[1].image = backdrop;
      copies[1].srcAccessMask = backdrop_initialized ? VK_ACCESS_SHADER_READ_BIT : 0;
      copies[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      copies[1].oldLayout = backdrop_initialized ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;
      copies[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
      vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
          VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, copies.size(), copies.data());
      const VkImageCopy region{{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0},
          {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {scene.width, scene.height, 1}};
      vkCmdCopyImage(command, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                     backdrop, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
      for (auto& copy : copies) {
        std::swap(copy.oldLayout, copy.newLayout);
        copy.newLayout = VK_IMAGE_LAYOUT_GENERAL;
      }
      copies[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
      copies[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
      copies[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      copies[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
      vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT,
          VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, copies.size(), copies.data());
      backdrop_initialized = true;
    };
    for (std::size_t rectangle_index = 0; rectangle_index < scene.rectangles.size(); ++rectangle_index) {
      const Rectangle& rectangle = scene.rectangles[rectangle_index];
      // A carrier is usually invisible itself; its rasters still draw here.
      const auto draw_carried = [&] {
        for (std::size_t raster_index : carried[rectangle_index]) draw_raster(raster_index);
      };
      if (!rectangle.visible) {
        draw_carried();
        continue;
      }
      for (const Step& step : rectangle_steps[rectangle_index]) {
        if (step.reads_backdrop) snapshot();
        vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, step.pipeline);
        std::array<float, 4> shader_params = rectangle.shader_params;
        float data_offset = static_cast<float>(data_offsets[rectangle_index]);
        float data_length = static_cast<float>(rectangle.shader_data.size());
        if (step.pass >= 0) {
          const ShaderPass& pass = rectangle.shader_passes[static_cast<std::size_t>(step.pass)];
          shader_params = pass.params;
          data_offset = static_cast<float>(pass_offsets[rectangle_index][static_cast<std::size_t>(step.pass)]);
          data_length = static_cast<float>(pass.data.size());
        } else if (rectangle.shader.empty()) {
          for (int corner = 0; corner < 4; ++corner)
            shader_params[corner] = rectangle.corner_radii[corner] < 0.0F
                ? rectangle.radius : rectangle.corner_radii[corner];
        }
        const PushConstants push{{rectangle.x, rectangle.y, rectangle.width, rectangle.height},
                                 {rectangle.radius, rectangle.border_width,
                                  static_cast<float>(rectangle.gradient),
                                  rectangle.exact_coverage ? 1.0F : 0.0F},
                                 rectangle.color, rectangle.color2, rectangle.border_color,
                                 rectangle.clip,
                                 {rectangle.clip_radius, data_offset, data_length, time},
                                 shader_params};
        vkCmdPushConstants(command, state_->pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                           sizeof(push), &push);
        if (step.output >= 0) {
          // Into a named image: every pixel of it, then copied in place.
          const auto extent = pass_extent(rectangle);
          vkCmdDispatch(command, (extent[0] + 7) / 8, (extent[1] + 7) / 8, 1);
          store_pass(step.output, extent);
          continue;
        }
        vkCmdDispatch(command,
                      (static_cast<std::uint32_t>(std::ceil(rectangle.width)) + 7) / 8,
                      (static_cast<std::uint32_t>(std::ceil(rectangle.height)) + 7) / 8, 1);
        barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                             &barrier);
      }
      draw_carried();
    }
    if (state_->shared_memory) {
      barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
      barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
      barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
      barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
      vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
      const VkBufferImageCopy copy{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                   {0, 0, 0}, {scene.width, scene.height, 1}};
      vkCmdCopyImageToBuffer(command, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback, 1, &copy);
      const VkBufferMemoryBarrier host{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, nullptr,
          VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT, VK_QUEUE_FAMILY_IGNORED,
          VK_QUEUE_FAMILY_IGNORED, readback, 0, VK_WHOLE_SIZE};
      vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                           0, 0, nullptr, 1, &host, 0, nullptr);
    } else {
    barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    barrier.srcQueueFamilyIndex = state_->queue_family;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1,
                         &barrier);
    }
    check(vkEndCommandBuffer(command), "vkEndCommandBuffer");
    const VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1,
                              &command, 0, nullptr};
    check(vkQueueSubmit(state_->queue, 1, &submit, VK_NULL_HANDLE), "vkQueueSubmit");
    check(vkQueueWaitIdle(state_->queue), "vkQueueWaitIdle");

#if defined(VW_ENABLE_SOFTWARE_FALLBACK)
    if (state_->shared_memory) {
      Frame frame{scene.width, scene.height, memfd_create("vw-frame", MFD_CLOEXEC), scene.width * 4, 0};
      frame.shared_memory = true;
      if (frame.fd < 0 || ftruncate(frame.fd, static_cast<off_t>(readback_size)) != 0)
        throw std::runtime_error("could not allocate wl_shm frame");
      void* source = nullptr;
      check(vkMapMemory(state_->device, readback_memory, 0, readback_size, 0, &source), "vkMapMemory(wl_shm)");
      void* mapping = mmap(nullptr, readback_size, PROT_READ | PROT_WRITE, MAP_SHARED, frame.fd, 0);
      if (mapping == MAP_FAILED) {
        vkUnmapMemory(state_->device, readback_memory);
        throw std::runtime_error("could not map wl_shm frame");
      }
      const auto* rgba = static_cast<const std::uint8_t*>(source);
      auto* argb = static_cast<std::uint32_t*>(mapping);
      for (std::size_t n = 0; n < readback_size / 4; ++n, rgba += 4)
        argb[n] = (std::uint32_t(rgba[3]) << 24) | (std::uint32_t(rgba[0]) << 16) |
                  (std::uint32_t(rgba[1]) << 8) | std::uint32_t(rgba[2]);
      munmap(mapping, readback_size);
      vkUnmapMemory(state_->device, readback_memory);
      cleanup();
      return frame;
    }
#endif

    const auto get_modifier = reinterpret_cast<PFN_vkGetImageDrmFormatModifierPropertiesEXT>(
        vkGetDeviceProcAddr(state_->device, "vkGetImageDrmFormatModifierPropertiesEXT"));
    const auto get_fd = reinterpret_cast<PFN_vkGetMemoryFdKHR>(
        vkGetDeviceProcAddr(state_->device, "vkGetMemoryFdKHR"));
    if (get_modifier == nullptr || get_fd == nullptr)
      throw std::runtime_error("Vulkan DMA-BUF export functions are unavailable");
    VkImageDrmFormatModifierPropertiesEXT modifier{
        VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT, nullptr, 0};
    check(get_modifier(state_->device, image, &modifier),
          "vkGetImageDrmFormatModifierPropertiesEXT");
    VkImageSubresource subresource{VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT, 0, 0};
    VkSubresourceLayout layout{};
    vkGetImageSubresourceLayout(state_->device, image, &subresource, &layout);
    VkMemoryGetFdInfoKHR fd_info{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, nullptr,
                                 image_memory, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    int dma_fd = -1;
    check(get_fd(state_->device, &fd_info, &dma_fd), "vkGetMemoryFdKHR");
    Frame frame{scene.width, scene.height, dma_fd,
                static_cast<std::uint32_t>(layout.rowPitch), modifier.drmFormatModifier};
    frame.drm_format = drm_format(depth);
    cleanup();
    return frame;
  } catch (...) {
    cleanup();
    throw;
  }
}

Frame::~Frame() {
  if (fd >= 0) close(fd);
}

Frame::Frame(std::uint32_t frame_width, std::uint32_t frame_height, int frame_fd,
             std::uint32_t frame_stride, std::uint64_t frame_modifier)
    : width(frame_width), height(frame_height), fd(frame_fd), stride(frame_stride),
      modifier(frame_modifier) {}

Frame::Frame(Frame&& other) noexcept
    : width(other.width), height(other.height), fd(other.fd), stride(other.stride),
      modifier(other.modifier), shared_memory(other.shared_memory), drm_format(other.drm_format) {
  other.fd = -1;
}

Frame& Frame::operator=(Frame&& other) noexcept {
  if (this == &other) return *this;
  if (fd >= 0) close(fd);
  width = other.width;
  height = other.height;
  fd = other.fd;
  stride = other.stride;
  modifier = other.modifier;
  shared_memory = other.shared_memory;
  drm_format = other.drm_format;
  other.fd = -1;
  return *this;
}

}  // namespace vw
