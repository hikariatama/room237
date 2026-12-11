#include "native_image.h"
#include "file_access.h"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>
#include <QFile>
#include <vector>

namespace core::native_image {

namespace {
// Each switch defaults to on; ROOM237_NATIVE_<X>=0 selects the FFmpeg path.
bool enabled(const char *name) { return qEnvironmentVariable(name) != QLatin1String("0"); }

struct Owned {
  CFTypeRef ref = nullptr;
  explicit Owned(CFTypeRef value) : ref(value) {}
  ~Owned() {
    if (ref) CFRelease(ref);
  }
  Owned(const Owned &) = delete;
  Owned &operator=(const Owned &) = delete;
};

CGImageSourceRef openSource(const QString &path) {
  const QByteArray bytes = QFile::encodeName(decoderPath(path));
  CFURLRef url = CFURLCreateFromFileSystemRepresentation(kCFAllocatorDefault, reinterpret_cast<const UInt8 *>(bytes.constData()), CFIndex(bytes.size()), false);
  if (!url) return nullptr;
  CGImageSourceRef source = CGImageSourceCreateWithURL(url, nullptr);
  CFRelease(url);
  return source;
}

std::optional<QByteArray> drawRgb(CGImageRef image, size_t w, size_t h, CGInterpolationQuality quality) {
  std::vector<uint8_t> rgba(w * h * 4);
  CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
  CGContextRef context = CGBitmapContextCreate(rgba.data(), w, h, 8, w * 4, space, kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
  CGColorSpaceRelease(space);
  if (!context) return std::nullopt;
  const CGRect rect = CGRectMake(0, 0, CGFloat(w), CGFloat(h));
  CGContextSetRGBFillColor(context, 0, 0, 0, 1);
  CGContextFillRect(context, rect);
  CGContextSetInterpolationQuality(context, quality);
  CGContextDrawImage(context, rect, image);
  CGContextRelease(context);
  const size_t pixels = w * h;
  QByteArray rgb(qsizetype(pixels * 3), Qt::Uninitialized);
  const uint8_t *src = rgba.data();
  uint8_t *dst = reinterpret_cast<uint8_t *>(rgb.data());
  for (size_t i = 0; i < pixels; ++i, src += 4, dst += 3) {
    dst[0] = src[0];
    dst[1] = src[1];
    dst[2] = src[2];
  }
  return rgb;
}

// Renders once: returns straight-alpha RGBA when any pixel has transparency, or packed RGB when opaque.
std::optional<std::pair<QByteArray, bool>> drawPreviewSinglePass(CGImageRef image, size_t w, size_t h) {
  const CGImageAlphaInfo info = CGImageGetAlphaInfo(image);
  const bool definitelyOpaque = info == kCGImageAlphaNone || info == kCGImageAlphaNoneSkipLast || info == kCGImageAlphaNoneSkipFirst;
  if (definitelyOpaque) {
    auto rgb = drawRgb(image, w, h, kCGInterpolationDefault);
    if (!rgb) return std::nullopt;
    return std::make_pair(std::move(*rgb), false);
  }
  const size_t pixels = w * h;
  std::vector<uint8_t> rgba(pixels * 4);
  CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
  CGContextRef context = CGBitmapContextCreate(rgba.data(), w, h, 8, w * 4, space, kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
  CGColorSpaceRelease(space);
  if (!context) return std::nullopt;
  CGContextDrawImage(context, CGRectMake(0, 0, CGFloat(w), CGFloat(h)), image);
  CGContextRelease(context);
  bool opaque = true;
  for (size_t i = 0; i < pixels; ++i) {
    if (rgba[i * 4 + 3] != 255) {
      opaque = false;
      break;
    }
  }
  if (opaque) {
    QByteArray rgb(qsizetype(pixels * 3), Qt::Uninitialized);
    const uint8_t *src = rgba.data();
    uint8_t *dst = reinterpret_cast<uint8_t *>(rgb.data());
    for (size_t i = 0; i < pixels; ++i, src += 4, dst += 3) {
      dst[0] = src[0];
      dst[1] = src[1];
      dst[2] = src[2];
    }
    return std::make_pair(std::move(rgb), false);
  }
  for (size_t i = 0; i < pixels; ++i) {
    const uint32_t alpha = rgba[i * 4 + 3];
    if (alpha > 0 && alpha < 255)
      for (int c = 0; c < 3; ++c) rgba[i * 4 + c] = uint8_t(std::min<uint32_t>((uint32_t(rgba[i * 4 + c]) * 255 + alpha / 2) / alpha, 255));
  }
  return std::make_pair(QByteArray(reinterpret_cast<const char *>(rgba.data()), qsizetype(rgba.size())), true);
}
}  // namespace

bool metadataEnabled() {
  static const bool on = enabled("ROOM237_NATIVE_META");
  return on;
}
bool thumbnailsEnabled() {
  static const bool on = enabled("ROOM237_NATIVE_THUMB");
  return on;
}
bool hashDecodeEnabled() {
  static const bool on = enabled("ROOM237_NATIVE_HASH");
  return on;
}

static std::optional<std::pair<quint32, quint32>> dimensionsOf(CGImageSourceRef source);
static std::optional<Thumbnail> thumbnailOf(CGImageSourceRef source, quint32 maxDim, float quality, int method);
static CGImageSourceRef sourceFromData(const QByteArray &bytes) {
  CFDataRef data = CFDataCreate(kCFAllocatorDefault, reinterpret_cast<const UInt8 *>(bytes.constData()), CFIndex(bytes.size()));
  if (!data) return nullptr;
  CGImageSourceRef source = CGImageSourceCreateWithData(data, nullptr);
  CFRelease(data);
  return source;
}

std::optional<std::pair<quint32, quint32>> dimensions(const QString &path) {
  CGImageSourceRef source = openSource(path);
  if (!source) return std::nullopt;
  Owned sourceOwner(source);
  return dimensionsOf(source);
}
std::optional<std::pair<quint32, quint32>> dimensionsFromData(const QByteArray &bytes) {
  CGImageSourceRef source = sourceFromData(bytes);
  if (!source) return std::nullopt;
  Owned sourceOwner(source);
  return dimensionsOf(source);
}
std::optional<Thumbnail> thumbnail(const QString &path, quint32 maxDim, float quality, int method) {
  CGImageSourceRef source = openSource(path);
  if (!source) return std::nullopt;
  Owned sourceOwner(source);
  return thumbnailOf(source, maxDim, quality, method);
}
std::optional<Thumbnail> thumbnailFromData(const QByteArray &bytes, quint32 maxDim, float quality, int method) {
  CGImageSourceRef source = sourceFromData(bytes);
  if (!source) return std::nullopt;
  Owned sourceOwner(source);
  return thumbnailOf(source, maxDim, quality, method);
}
std::optional<QByteArray> blurFromImage(const QByteArray &bytes) {
  CGImageSourceRef source = sourceFromData(bytes);
  if (!source) return std::nullopt;
  Owned sourceOwner(source);
  CGImageRef image = CGImageSourceCreateImageAtIndex(source, 0, nullptr);
  if (!image) return std::nullopt;
  const auto blur = drawRgb(image, 16, 16, kCGInterpolationHigh);
  CGImageRelease(image);
  if (!blur) return std::nullopt;
  return encodeWebp(*blur, 16, 16, false, 20.0f, 0);
}

static std::optional<std::pair<quint32, quint32>> dimensionsOf(CGImageSourceRef source) {
  const void *keys[] = {kCGImageSourceShouldCache};
  const void *values[] = {kCFBooleanFalse};
  Owned options(CFDictionaryCreate(kCFAllocatorDefault, keys, values, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks));
  CFDictionaryRef props = CGImageSourceCopyPropertiesAtIndex(source, 0, CFDictionaryRef(options.ref));
  if (!props) return std::nullopt;
  Owned propsOwner(props);
  auto read = [&](CFStringRef key) -> std::optional<quint32> {
    auto number = CFNumberRef(CFDictionaryGetValue(props, key));
    if (!number) return std::nullopt;
    int64_t out = 0;
    if (!CFNumberGetValue(number, kCFNumberSInt64Type, &out) || out <= 0) return std::nullopt;
    return quint32(out);
  };
  const auto width = read(kCGImagePropertyPixelWidth), height = read(kCGImagePropertyPixelHeight);
  if (!width || !height) return std::nullopt;
  // Orientations 5-8 turn the picture by 90 degrees; everything downstream works in display dimensions.
  if (read(kCGImagePropertyOrientation).value_or(1) >= 5) return std::make_pair(*height, *width);
  return std::make_pair(*width, *height);
}

QByteArray downsampleTo16Rgb(const QByteArray &pixels, size_t w, size_t h, bool alpha) {
  const auto *src = reinterpret_cast<const uint8_t *>(pixels.constData());
  const size_t stride = alpha ? 4 : 3;
  QByteArray out(16 * 16 * 3, Qt::Uninitialized);
  auto *dst = reinterpret_cast<uint8_t *>(out.data());
  for (size_t dy = 0; dy < 16; ++dy) {
    const size_t y0 = (dy * h) / 16;
    const size_t y1 = std::max(y0 + 1, ((dy + 1) * h) / 16);
    for (size_t dx = 0; dx < 16; ++dx) {
      const size_t x0 = (dx * w) / 16;
      const size_t x1 = std::max(x0 + 1, ((dx + 1) * w) / 16);
      uint64_t r = 0, g = 0, b = 0, count = 0;
      for (size_t y = y0; y < y1; ++y) {
        const uint8_t *row = src + (y * w + x0) * stride;
        for (size_t x = x0; x < x1; ++x, row += stride) {
          if (alpha && row[3] < 255) {
            const uint32_t a = row[3];
            r += (uint32_t(row[0]) * a + 127) / 255;
            g += (uint32_t(row[1]) * a + 127) / 255;
            b += (uint32_t(row[2]) * a + 127) / 255;
          } else {
            r += row[0];
            g += row[1];
            b += row[2];
          }
          ++count;
        }
      }
      const size_t idx = (dy * 16 + dx) * 3;
      dst[idx] = uint8_t(r / count);
      dst[idx + 1] = uint8_t(g / count);
      dst[idx + 2] = uint8_t(b / count);
    }
  }
  return out;
}

static std::optional<Thumbnail> thumbnailOf(CGImageSourceRef source, quint32 maxDim, float quality, int method) {
  const int64_t max = maxDim;
  Owned number(CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt64Type, &max));
  const void *keys[] = {kCGImageSourceCreateThumbnailFromImageAlways, kCGImageSourceCreateThumbnailWithTransform, kCGImageSourceThumbnailMaxPixelSize, kCGImageSourceShouldCache};
  const void *values[] = {kCFBooleanTrue, kCFBooleanTrue, number.ref, kCFBooleanFalse};
  Owned options(CFDictionaryCreate(kCFAllocatorDefault, keys, values, 4, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks));
  CGImageRef image = CGImageSourceCreateThumbnailAtIndex(source, 0, CFDictionaryRef(options.ref));
  if (!image) return std::nullopt;
  const size_t w = CGImageGetWidth(image), h = CGImageGetHeight(image);
  std::optional<QByteArray> preview;
  bool alpha = false;
  if (w > 0 && h > 0) {
    if (auto rendered = drawPreviewSinglePass(image, w, h)) {
      preview = std::move(rendered->first);
      alpha = rendered->second;
    }
  }
  CGImageRelease(image);
  if (!preview) return std::nullopt;
  const QByteArray blur = downsampleTo16Rgb(*preview, w, h, alpha);
  auto main = encodeWebp(*preview, int(w), int(h), alpha, quality, method);
  auto small = encodeWebp(blur, 16, 16, false, 20.0f, 0);
  if (!main || !small) return std::nullopt;
  return Thumbnail{*main, *small};
}

}  // namespace core::native_image
