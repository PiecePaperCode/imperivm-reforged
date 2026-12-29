#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include <SDL3/SDL.h>

namespace imperivm::app {

/// The original Windows executable is an asset source. No Windows code is
/// loaded or run here. Cursor groups name a bitmap and its transparency mask.
class RetailCursors {
 public:
  explicit RetailCursors(std::span<const std::uint8_t> file) : file_(file) {
    const std::size_t pe = word(file_, 0x3c, 4);
    if (word(file_, 0, 2) != 0x5a4d || !fits(file_, pe, 24) ||
        word(file_, pe, 4) != 0x4550) return;
    const std::size_t optional = pe + 24;
    const std::size_t optional_size = word(file_, pe + 20, 2);
    if (!fits(file_, optional, optional_size) || optional_size < 120 ||
        word(file_, optional, 2) != 0x10b || word(file_, optional + 92, 4) < 3) return;
    const std::size_t sections = word(file_, pe + 6, 2);
    const std::size_t start = optional + optional_size;
    if (!fits(file_, start, sections * 40)) return;
    section_table_ = file_.subspan(start, sections * 40);
    resources_ = mapped(word(file_, optional + 112, 4), word(file_, optional + 116, 4));
  }

  SDL_Cursor* create(std::string_view name) const {
    const auto group = resource(12, name, 0);
    if (!fits(group, 0, 20) || word(group, 2, 2) != 2 ||
        word(group, 4, 2) == 0) return nullptr;
    return decode(resource(1, {}, word(group, 18, 2)));
  }

 private:
  using Bytes = std::span<const std::uint8_t>;
  static bool fits(Bytes bytes, std::size_t at, std::size_t size) {
    return at <= bytes.size() && size <= bytes.size() - at;
  }

  static std::uint32_t word(Bytes bytes, std::size_t at, std::size_t width) {
    if (!fits(bytes, at, width)) return 0;
    std::uint32_t value = 0;
    for (std::size_t i = 0; i < width; ++i) value |= std::uint32_t{bytes[at + i]} << (8 * i);
    return value;
  }

  Bytes mapped(std::uint32_t rva, std::uint32_t size) const {
    for (std::size_t section = 0; section < section_table_.size(); section += 40) {
      const auto base = word(section_table_, section + 12, 4);
      const auto length = word(section_table_, section + 16, 4);
      if (rva < base || rva - base > length || size > length - (rva - base)) continue;
      const std::size_t offset = std::size_t{word(section_table_, section + 20, 4)} + (rva - base);
      if (fits(file_, offset, size)) return file_.subspan(offset, size);
    }
    return {};
  }

  static constexpr std::uint32_t kDirectory = 0x80000000u;

  bool name_is(std::uint32_t key, std::string_view name) const {
    if ((key & kDirectory) == 0) return false;
    const std::size_t at = key & ~kDirectory;
    if (!fits(resources_, at, 2 + 2 * name.size()) || word(resources_, at, 2) != name.size()) return false;
    for (std::size_t i = 0; i < name.size(); ++i) {
      if (word(resources_, at + 2 + 2 * i, 2) != static_cast<unsigned char>(name[i])) return false;
    }
    return true;
  }

  Bytes entries(std::size_t dir) const {
    if (!fits(resources_, dir, 16)) return {};
    const std::size_t count = word(resources_, dir + 12, 2) + word(resources_, dir + 14, 2);
    return fits(resources_, dir + 16, count * 8) ? resources_.subspan(dir + 16, count * 8) : Bytes{};
  }

  std::uint32_t child(std::size_t dir, std::uint32_t id, std::string_view name = {}) const {
    const auto table = entries(dir);
    for (std::size_t at = 0; at < table.size(); at += 8) {
      const auto key = word(table, at, 4);
      if (name.empty() ? key == id : name_is(key, name)) return word(table, at + 4, 4);
    }
    return 0;
  }

  Bytes resource(std::uint32_t type, std::string_view name, std::uint32_t id) const {
    const auto type_dir = child(0, type);
    if ((type_dir & kDirectory) == 0) return {};
    const auto language_dir = child(type_dir & ~kDirectory, id, name);
    if ((language_dir & kDirectory) == 0) return {};
    const auto languages = entries(language_dir & ~kDirectory);
    if (languages.empty()) return {};
    const auto leaf = word(languages, 4, 4);
    if (!fits(resources_, leaf, 16)) return {};
    return mapped(word(resources_, leaf, 4), word(resources_, leaf + 4, 4));
  }

  static SDL_Cursor* decode(Bytes data) {
    if (!fits(data, 0, 44) || word(data, 4, 4) != 40 || word(data, 20, 4) != 0) return nullptr;
    const auto w = word(data, 8, 4);
    const auto doubled_height = word(data, 12, 4);
    const auto h = doubled_height / 2;
    const auto depth = word(data, 18, 2);
    const auto x_hot = word(data, 0, 2);
    const auto y_hot = word(data, 2, 2);
    if (w == 0 || w > 256 || h == 0 || h > 256 || doubled_height % 2 != 0 ||
        x_hot >= w || y_hot >= h || (depth != 1 && depth != 4 && depth != 8)) return nullptr;
    const auto used = word(data, 36, 4);
    const auto colors = used == 0 ? 1u << depth : used;
    if (colors > (1u << depth)) return nullptr;
    const auto color_stride = ((w * depth + 31) / 32) * 4;
    const auto mask_stride = ((w + 31) / 32) * 4;
    const auto color = 44 + colors * 4;
    const auto mask = color + color_stride * h;
    if (!fits(data, color, (color_stride + mask_stride) * h)) return nullptr;
    SDL_Surface* surface = SDL_CreateSurface(static_cast<int>(w), static_cast<int>(h),
                                             SDL_PIXELFORMAT_RGBA32);
    if (surface == nullptr) return nullptr;
    for (std::uint32_t y = 0; y < h; ++y) {
      auto* row = static_cast<std::uint8_t*>(surface->pixels) + y * surface->pitch;
      const auto source = h - 1 - y;
      for (std::uint32_t x = 0; x < w; ++x) {
        const auto bit = x * depth;
        const auto index = (data[color + source * color_stride + bit / 8] >>
                            (8 - depth - bit % 8)) & ((1u << depth) - 1);
        const auto palette = 44 + (index < colors ? index : 0) * 4;
        row[x * 4] = data[palette + 2];
        row[x * 4 + 1] = data[palette + 1];
        row[x * 4 + 2] = data[palette];
        row[x * 4 + 3] = (data[mask + source * mask_stride + x / 8] & (0x80u >> (x % 8))) ? 0 : 255;
      }
    }
    SDL_Cursor* cursor = SDL_CreateColorCursor(surface, static_cast<int>(x_hot),
                                               static_cast<int>(y_hot));
    SDL_DestroySurface(surface);
    return cursor;
  }

  Bytes file_;
  Bytes section_table_;
  Bytes resources_;
};

}  // namespace imperivm::app
