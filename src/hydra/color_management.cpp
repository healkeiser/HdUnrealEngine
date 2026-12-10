#include "color_management.h"
#include "displacement.h"
#include "pxr/base/work/loops.h"
#include <algorithm>
#include "pxr/base/tf/getenv.h"
#include "pxr/base/tf/diagnostic.h"
#include "pxr/base/tf/stringUtils.h"
#include "pxr/usd/ar/asset.h"
#include "pxr/usd/ar/packageUtils.h"
#include "pxr/usd/ar/resolvedPath.h"
#include "pxr/usd/ar/resolver.h"
#include "pxr/usd/usdShade/udimUtils.h"
#if defined(HDUE_HOUDINI)
#include <IMG/IMG_File.h>
#include <IMG/IMG_Plane.h>
#include <IMG/IMG_Stat.h>
#include <OpenColorIO/OpenColorIO.h>
#include <OpenImageIO/imagebuf.h>
#include <OpenImageIO/imageio.h>
namespace OCIO = OCIO_NAMESPACE;
#endif
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

PXR_NAMESPACE_OPEN_SCOPE
namespace {
// UE's working space, by its name in OCIO's built-in config: OCIO relates it to the host config through the config's
// interchange role (ACES2065-1), whatever the config calls its own linear Rec.709 space, if it has one.
constexpr const char* Rec709 = "Linear Rec.709 (sRGB)";
struct ColorManagement {
    std::string sceneLinear = Rec709;
    bool identity = true;
#if defined(HDUE_HOUDINI)
    OCIO::ConstConfigRcPtr config;  // null: no colour management (disabled, or not relatable to linear Rec.709)
    OCIO::ConstCPUProcessorRcPtr toScene, fromScene;
    bool viewTransforms = false;  // the default view does more than encode scene_linear for the display
#endif
};
#if defined(HDUE_HOUDINI)
// Whether the config's default display and view is a display transform of its own (ACES, AgX) rather than an sRGB
// encode of scene_linear (Houdini's default, Un-tone-mapped): an sRGB-encoded ramp taken back through that view's
// inverse lands on toScene's result only for the encode.
bool viewTransforms(const OCIO::ConstConfigRcPtr& config, const char* scene,
                    const OCIO::ConstCPUProcessorRcPtr& toScene) {
    const char* display = config->getDefaultDisplay();
    const char* view = config->getDefaultView(display);
    if (!display || !*display || !view || !*view) return false;
    const auto group = OCIO::GroupTransform::Create();
    const auto encode = OCIO::ExponentWithLinearTransform::Create();
    encode->setGamma({2.4, 2.4, 2.4, 1.0});
    encode->setOffset({0.055, 0.055, 0.055, 0.0});
    encode->setDirection(OCIO::TRANSFORM_DIR_INVERSE);
    group->appendTransform(encode);
    const auto inverse = OCIO::DisplayViewTransform::Create();
    inverse->setSrc(scene);
    inverse->setDisplay(display);
    inverse->setView(view);
    inverse->setDirection(OCIO::TRANSFORM_DIR_INVERSE);
    group->appendTransform(inverse);
    const auto processor = config->getProcessor(group)->getDefaultCPUProcessor();
    // OCIO does not fold an encode and its inverse into a no-op: compare with toScene on a ramp instead.
    for (int i = 0; i <= 16; ++i) {
        const float v = i / 16.f;
        float a[3] = {v, v * 0.5f, v * 0.25f}, b[3] = {v, v * 0.5f, v * 0.25f};
        processor->applyRGB(a);
        toScene->applyRGB(b);
        for (int c = 0; c < 3; ++c)
            if (std::abs(a[c] - b[c]) > 1e-4f) return true;
    }
    return false;
}
void applyRows(const OCIO::ConstCPUProcessorRcPtr& processor, std::vector<float>& rgba) {
    // Rows of 16k pixels in parallel: one thread took 10-30 ms per 1080p frame.
    const size_t pixels = rgba.size() / 4, chunk = 16384;
    WorkParallelForN((pixels + chunk - 1) / chunk, [&](size_t begin, size_t end) {
        for (size_t c = begin; c < end; ++c) {
            OCIO::PackedImageDesc image(rgba.data() + c * chunk * 4, long(std::min(chunk, pixels - c * chunk)), 1, 4);
            processor->apply(image);
        }
    });
}
#endif
const ColorManagement& management() {
    static ColorManagement result;
    static std::once_flag once;
    std::call_once(once, [] {
#if defined(HDUE_HOUDINI)
        if (!TfGetenvBool("HDUE_COLOR_MANAGEMENT", true)) return;
        try {
            const auto config = OCIO::GetCurrentConfig();
            const auto scene = config->getColorSpace(OCIO::ROLE_SCENE_LINEAR);
            if (!scene) return;
            result.sceneLinear = scene->getName();
            result.toScene = OCIO::Config::GetProcessorFromBuiltinColorSpace(Rec709, config, scene->getName())
                                 ->getDefaultCPUProcessor();
            result.fromScene = OCIO::Config::GetProcessorToBuiltinColorSpace(config, scene->getName(), Rec709)
                                   ->getDefaultCPUProcessor();
            result.identity = result.toScene->isNoOp();
            result.config = config;
            result.viewTransforms = viewTransforms(config, scene->getName(), result.toScene);
        } catch (const OCIO::Exception& error) {
            TF_WARN("hdUE: OCIO colour management disabled (output stays linear Rec.709): %s", error.what());
        }
#endif
    });
    return result;
}
// file converted into hdUE's texture cache (%TEMP%/hdue_ocio) by write(source, pending path), each tile of a UDIM
// pattern (<UDIM> in the name) under the same pattern, as files of the extension extensionOf gives for its first image;
// key names the conversion, the sources' times its input (a packaged image's: its package's). Returns the converted
// file or pattern, file itself when it has no image to read, or empty when one cannot be converted.
std::string cachedConversion(const std::string& file, const std::string& key,
                             const std::function<std::string(const std::string&)>& extensionOf,
                             const std::function<bool(const std::string&, const std::string&)>& write) {
    const auto folder = std::filesystem::temp_directory_path() / "hdue_ocio";
    static std::mutex convert;
    std::lock_guard lock(convert);
    std::error_code error;
    // UE copies textures when they load, so the cache only saves converting again. Each process first evicts the
    // conversions it has not used for a week, and a hit counts as a use.
    static std::once_flag evict;
    std::call_once(evict, [&] {
        const auto expired = std::filesystem::file_time_type::clock::now() - std::chrono::hours(24 * 7);
        for (const auto& entry : std::filesystem::directory_iterator(folder, error)) {
            std::error_code ignored;
            if (entry.last_write_time(ignored) < expired) std::filesystem::remove(entry.path(), ignored);
        }
    });
    std::filesystem::create_directories(folder, error);
    std::string extension;
    // One image into cached, unless it is there already.
    const auto converted = [&](const std::string& source, const std::filesystem::path& cached) {
        std::error_code missing;
        if (std::filesystem::exists(cached, missing)) {
            std::filesystem::last_write_time(cached, std::filesystem::file_time_type::clock::now(), missing);
            return true;
        }
        // Written beside, then renamed: another process (husk on a farm node) shares the folder and must never read a
        // half-written file.
        const auto pending = cached.parent_path() /
                             (cached.stem().string() + "." +
                              std::to_string(std::hash<std::thread::id>{}(std::this_thread::get_id()) ^
                                             uint64_t(std::chrono::steady_clock::now().time_since_epoch().count())) +
                              ".pending" + extension);
        if (write(source, pending.string())) {
            std::error_code renamed;
            std::filesystem::rename(pending, cached, renamed);
            if (!renamed || std::filesystem::exists(cached, missing)) {  // another process won the race: same image
                std::filesystem::remove(pending, missing);
                return true;
            }
        }
        std::filesystem::remove(pending, missing);
        return false;
    };
    // The images: the file, or each tile of a UDIM pattern (four digits in place of <UDIM>), converted under the
    // same pattern.
    std::vector<std::pair<std::string, std::string>> images;  // source, tile number (empty: not a UDIM set)
    const auto token = file.find("<UDIM>");
    if (token == std::string::npos) {
        images.emplace_back(file, "");
    } else if (ArIsPackageRelativePath(file)) {
        // A package is no folder to list: USD names the tiles it holds.
        images = UsdShadeUdimUtils::ResolveUdimTilePaths(file, {});
    } else {
        const std::filesystem::path prefix(file.substr(0, token));
        const auto head = prefix.filename().string(), tail = file.substr(token + 6);
        for (const auto& entry : std::filesystem::directory_iterator(prefix.parent_path(), error)) {
            const auto name = entry.path().filename().string();
            if (name.size() != head.size() + 4 + tail.size() || name.compare(0, head.size(), head) ||
                name.compare(name.size() - tail.size(), tail.size(), tail))
                continue;
            const auto digits = name.substr(head.size(), 4);
            if (std::all_of(digits.begin(), digits.end(), [](char c) { return c >= '0' && c <= '9'; }))
                images.emplace_back(entry.path().string(), digits);
        }
    }
    std::string stamps;
    for (const auto& [source, tile] : images) {
        stamps += "|" + tile;
        // A source in the cache is another conversion's result (a .rat made a PNG, an image copied out of a package):
        // its name holds its origin and that origin's time, and each use sets its own time.
        if (std::filesystem::path(source).parent_path() == folder) continue;
        const auto stamp = std::filesystem::last_write_time(
            ArIsPackageRelativePath(source) ? ArSplitPackageRelativePathOuter(source).first : source, error);
        if (error) return file;
        stamps += std::to_string(stamp.time_since_epoch().count());
    }
    if (images.empty()) return file;
    extension = extensionOf(images.front().first);
    if (extension.empty()) return {};
    const auto name = std::to_string(std::hash<std::string>{}(file + "|" + key + stamps));
    for (const auto& [source, tile] : images)
        if (!converted(source, folder / (name + (tile.empty() ? "" : "." + tile) + extension))) return {};
    return (folder / (name + (token == std::string::npos ? "" : ".<UDIM>") + extension)).string();
}
}  // namespace
bool HdUESceneLinearIsRec709() { return management().identity; }
void HdUEToSceneLinear(std::vector<float>& rgba) {
#if defined(HDUE_HOUDINI)
    const auto& m = management();
    if (m.identity || rgba.size() < 4) return;
    applyRows(m.toScene, rgba);
#else
    (void)rgba;
#endif
}
bool HdUEViewTransformsDisplay() {
#if defined(HDUE_HOUDINI)
    return management().viewTransforms;
#else
    return false;
#endif
}
GfVec3f HdUEFromSceneLinear(const GfVec3f& color) {
#if defined(HDUE_HOUDINI)
    const auto& m = management();
    if (m.identity) return color;
    float rgb[3] = {color[0], color[1], color[2]};
    m.fromScene->applyRGB(rgb);
    return GfVec3f(rgb[0], rgb[1], rgb[2]);
#else
    return color;
#endif
}
void HdUEFromSceneLinear(GfVec3f* colors, size_t count) {
#if defined(HDUE_HOUDINI)
    const auto& m = management();
    if (m.identity || !count) return;
    OCIO::PackedImageDesc image(colors, long(count), 1, 3);
    m.fromScene->apply(image);
#else
    (void)colors;
    (void)count;
#endif
}
bool HdUERawColorSpace(const std::string& space) {
    const auto lower = TfStringToLower(space);
    return lower.find("raw") != std::string::npos || lower == "data";
}
bool HdUESRGBColorSpace(const std::string& space) {
    const auto lower = TfStringToLower(space);
    return lower.find("srgb") != std::string::npos && lower.find("lin") == std::string::npos;
}
std::string HdUELinearRec709Texture(const std::string& file, const std::string& space) {
#if defined(HDUE_HOUDINI)
    const auto& m = management();
    auto extension = std::filesystem::path(file).extension().string();
    for (auto& c : extension) c = char(tolower(c));
    const bool floating = extension == ".exr" || extension == ".hdr";
    const bool unnamed = space.empty() || TfStringToLower(space) == "auto";
    if (!m.config || HdUERawColorSpace(space) || HdUESRGBColorSpace(space) || (unnamed && !floating)) return file;
    const std::string from = unnamed ? m.sceneLinear : space;
    OCIO::ConstCPUProcessorRcPtr processor;
    try {
        const auto source = m.config->getColorSpace(from.c_str());
        if (!source) {
            static std::mutex mutex;
            static std::set<std::string> warned;
            std::lock_guard lock(mutex);
            if (warned.insert(from).second)
                TF_WARN("hdUE: the OCIO config has no colour space %s; textures tagged with it are used as is",
                        from.c_str());
            return file;
        }
        if (source->isData()) return file;
        processor = OCIO::Config::GetProcessorToBuiltinColorSpace(m.config, source->getName(), Rec709)
                        ->getDefaultCPUProcessor();
        if (processor->isNoOp()) return file;
    } catch (const OCIO::Exception& error) {
        TF_WARN("hdUE: %s: %s", from.c_str(), error.what());
        return file;
    }
    // Read as float: an 8-bit image in a linear space (acescg, lin_rec709 primaries aside) would band if kept 8-bit.
    const auto write = [&](const std::string& source, const std::string& pending) {
        OIIO::ImageBuf image(source);
        if (!image.read(0, 0, true, OIIO::TypeDesc::FLOAT) || !image.localpixels() || image.nchannels() < 3)
            return false;
        const auto& spec = image.spec();
        const auto pixel = std::ptrdiff_t(spec.nchannels * sizeof(float));
        OCIO::PackedImageDesc pixels(image.localpixels(), spec.width, spec.height * spec.depth,
                                     std::min(spec.nchannels, 4), OCIO::BIT_DEPTH_F32, sizeof(float), pixel,
                                     pixel * spec.width);
        processor->apply(pixels);
        return image.write(pending, OIIO::TypeDesc::HALF);
    };
    // The config's identity and this conversion's version: another config with the same space names (ACES 1 and 2),
    // or a change to the conversion below, must not reuse an EXR. Bump kConversion when the conversion changes.
    constexpr int kConversion = 1;
    const auto converted = cachedConversion(
        file, from + "|" + m.sceneLinear + "|" + m.config->getCacheID() + "|" + std::to_string(kConversion),
        [](const std::string&) { return std::string(".exr"); }, write);
    if (converted.empty()) {
        TF_WARN("hdUE: could not convert %s from %s to linear Rec.709; using it as is", file.c_str(), from.c_str());
        return file;
    }
    return converted;
#else
    (void)space;
    return file;
#endif
}
std::string HdUEDecodableTexture(const std::string& file) {
    // An image inside a package (a .usdz: Houdini ships its lookdev shader ball as one) is no file UE can open: its
    // bytes are copied out to the texture cache, and that file is the image.
    if (ArIsPackageRelativePath(file)) {
        const auto extension = [](const std::string& source) {
            return std::filesystem::path(ArSplitPackageRelativePathInner(source).second).extension().string();
        };
        const auto extract = [](const std::string& source, const std::string& pending) {
            const auto asset = ArGetResolver().OpenAsset(ArResolvedPath(source));
            const auto bytes = asset ? asset->GetBuffer() : nullptr;
            std::ofstream out(pending, std::ios::binary);
            return bytes && out.write(bytes.get(), std::streamsize(asset->GetSize())).flush().good();
        };
        const auto extracted = cachedConversion(file, "package|1", extension, extract);
        return extracted.empty() || extracted == file ? std::string() : HdUEDecodableTexture(extracted);
    }
    // The images UE decodes (ImageWrapperModule.cpp GetImageFormatFromExtension, FImageUtils::LoadImage).
    static const std::set<std::string> decodable{"png",  "jpg", "jpeg", "uej", "bmp",  "ico", "exr",
                                                 "icns", "tga", "hdr",  "tif", "tiff", "tx",  "dds"};
    if (decodable.count(TfStringToLower(TfStringGetSuffix(file)))) return file;
#if defined(HDUE_HOUDINI)
    // Any other (Houdini's .rat and .pic, Photoshop, SGI, ...) through Houdini's image library, as Karma reads them
    // (Houdini's OpenImageIO has no .rat reader). Integer images become PNG and float ones EXR, so the texels stay as
    // stored and the material's sRGB or linear decoding applies as to the original: IMG converts the colour space
    // between integer and float files (an 8-bit .rat written as EXR would be linearised).
    const auto extensionOf = [](const std::string& source) {
        const auto image = IMG_File::open(source.c_str());
        if (!image) return std::string();
        const auto type = image->getStat().getPlane()->getDataType();
        return std::string(type == IMG_FLOAT || type == IMG_HALF ? ".exr" : ".png");
    };
    const auto write = [](const std::string& source, const std::string& pending) {
        return IMG_File::copyToFile(source.c_str(), pending.c_str());
    };
    // Bump the version when the conversion changes.
    const auto converted = cachedConversion(file, "decodable|1", extensionOf, write);
    if (!converted.empty() && decodable.count(TfStringToLower(TfStringGetSuffix(converted)))) return converted;
#endif
    return {};
}
HdUEImage HdUEReadImageFloats(const std::string& file, const std::function<bool(int, int)>& accept) {
#if defined(HDUE_HOUDINI)
    const auto input = OIIO::ImageInput::open(file);
    if (!input) {
        OIIO::geterror();  // retrieved, or OpenImageIO prints it unattributed when the process ends
        return {};
    }
    // The header first: its size is allocated before reading, so a bad header cannot ask for tens of GB. Only the
    // first four channels are read (a sampler reads no more): a render's EXR can hold dozens.
    const auto& spec = input->spec();
    const int channels = std::min(spec.nchannels, 4);
    if (channels <= 0 || spec.depth > 1 || !accept(spec.width, spec.height)) return {};
    HdUEImage image;
    image.texels.resize(size_t(spec.width) * spec.height * channels);
    if (!input->read_image(0, 0, 0, channels, OIIO::TypeDesc::FLOAT, image.texels.data())) {
        TF_WARN("hdUE cannot read %s: %s", file.c_str(), input->geterror().c_str());
        return {};
    }
    image.width = spec.width;
    image.height = spec.height;
    image.channels = channels;
    return image;
#else
    (void)file;
    (void)accept;
    return {};
#endif
}
PXR_NAMESPACE_CLOSE_SCOPE
