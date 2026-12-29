#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace imperivm::platform {

struct WindowSize {
  std::int32_t width = 0;
  std::int32_t height = 0;

  friend constexpr bool operator==(const WindowSize&, const WindowSize&) = default;
};

// Resolution indices 0..7 are the retail Settings.ini values. New sizes are
// appended so existing installations and user profiles keep their meaning.
inline constexpr std::array<WindowSize, 14> kWindowResolutions{{
    {1024, 768}, {1280, 800}, {1280, 1024}, {1440, 900}, {1600, 900}, {1680, 1050}, {1920, 1080},
    {1920, 1200}, {2560, 1080}, {2560, 1440}, {2560, 1600}, {3440, 1440}, {3840, 1600}, {3840, 2160},
}};

[[nodiscard]] constexpr WindowSize window_size_for_resolution(std::int32_t index) noexcept {
  if (index < 0 || static_cast<std::size_t>(index) >= kWindowResolutions.size()) {
    return kWindowResolutions.front();
  }
  return kWindowResolutions[static_cast<std::size_t>(index)];
}

/// Keep the requested preference separately; this only gives SDL a size that
/// fits the current display's usable client area.
[[nodiscard]] constexpr WindowSize fit_window_to_usable_area(WindowSize requested,
                                                              std::int32_t usable_width,
                                                              std::int32_t usable_height) noexcept {
  if (requested.width <= 0 || requested.height <= 0) return {};
  if (usable_width <= 0 || usable_height <= 0) return requested;
  if (requested.width <= usable_width && requested.height <= usable_height) return requested;
  const std::int64_t width_limited = static_cast<std::int64_t>(requested.height) * usable_width;
  const std::int64_t height_limited = static_cast<std::int64_t>(requested.width) * usable_height;
  if (width_limited <= height_limited) {
    return {usable_width,
            std::max<std::int32_t>(1, static_cast<std::int32_t>(width_limited / requested.width))};
  }
  return {std::max<std::int32_t>(1, static_cast<std::int32_t>(height_limited / requested.height)),
          usable_height};
}

struct CameraPan {
  std::int32_t dx = 0;
  std::int32_t dy = 0;

  friend constexpr bool operator==(const CameraPan&, const CameraPan&) = default;
};

struct CameraEdgeInput {
  float x = 0.0F;
  float y = 0.0F;

  friend constexpr bool operator==(const CameraEdgeInput&, const CameraEdgeInput&) = default;
};

[[nodiscard]] constexpr bool camera_input_allowed(bool view_locked,
                                                   bool input_blocked) noexcept {
  return !view_locked && !input_blocked;
}

[[nodiscard]] inline CameraEdgeInput camera_edge_input(float x, float y, std::int32_t width,
                                                        std::int32_t height, std::int32_t edge_size,
                                                        bool focused, bool enabled,
                                                        bool over_hud_button = false) noexcept {
  if (!focused || !enabled || width <= 0 || height <= 0 || edge_size <= 0 || !std::isfinite(x) ||
      !std::isfinite(y) || x < 0.0F || y < 0.0F || x >= width || y >= height) {
    return {};
  }

  const auto pressure = [edge_size](float position, std::int32_t extent) {
    const std::int32_t zone = std::min(edge_size, extent / 2);
    if (zone <= 0) return 0.0F;
    if (position < zone) {
      const float strength = (static_cast<float>(zone) - position) / static_cast<float>(zone);
      return -(strength * strength);
    }
    if (position >= extent - zone) {
      const float strength = (position - static_cast<float>(extent - zone) + 1.0F) /
                             static_cast<float>(zone);
      return strength * strength;
    }
    return 0.0F;
  };

  CameraEdgeInput input{pressure(x, width), pressure(y, height)};
  // Over a lower-bar button the graded bottom zone would pan the map while
  // the player aims at the button; only the window's last row scrolls down.
  if (over_hud_button && input.y > 0.0F) input.y = y >= static_cast<float>(height - 1) ? 1.0F : 0.0F;
  const float magnitude = std::hypot(input.x, input.y);
  if (magnitude > 1.0F) {
    input.x /= magnitude;
    input.y /= magnitude;
  }
  return input;
}

/// A coarse pixel equivalent retained for callers that need an instantaneous
/// edge-speed estimate; interactive camera motion uses CameraEdgeMotion below.
[[nodiscard]] inline CameraPan camera_edge_pan(std::int32_t x, std::int32_t y,
                                               std::int32_t width, std::int32_t height,
                                               std::int32_t edge_size, std::int32_t speed,
                                               bool focused, bool enabled) noexcept {
  if (speed <= 0) return {};
  const CameraEdgeInput input = camera_edge_input(static_cast<float>(x), static_cast<float>(y),
                                                  width, height, edge_size, focused, enabled);
  return {static_cast<std::int32_t>(std::lround(input.x * speed)),
          static_cast<std::int32_t>(std::lround(input.y * speed))};
}

class CameraEdgeMotion {
 public:
  /// `max_speed` is pixels per second. The frame interval is capped so a long
  /// pause or background-tab stall cannot turn into a large camera jump.
  [[nodiscard]] CameraPan advance(CameraEdgeInput input, std::uint64_t elapsed_ns,
                                  std::int32_t max_speed) noexcept {
    if (!std::isfinite(input.x) || !std::isfinite(input.y) || max_speed <= 0 ||
        (input.x == 0.0F && input.y == 0.0F)) {
      reset();
      return {};
    }

    const float input_magnitude = std::hypot(input.x, input.y);
    if (input_magnitude > 1.0F) {
      input.x /= input_magnitude;
      input.y /= input_magnitude;
    }

    const double target_x = static_cast<double>(input.x) * max_speed;
    const double target_y = static_cast<double>(input.y) * max_speed;
    if ((velocity_x_ != 0.0 && target_x * velocity_x_ < 0.0) ||
        (velocity_y_ != 0.0 && target_y * velocity_y_ < 0.0)) {
      reset();
    }

    const std::uint64_t bounded_ns = std::min<std::uint64_t>(elapsed_ns, kMaxFrameNs);
    if (bounded_ns == 0) return {};
    const double seconds = static_cast<double>(bounded_ns) / 1'000'000'000.0;
    const double difference_x = target_x - velocity_x_;
    const double difference_y = target_y - velocity_y_;
    const double difference = std::hypot(difference_x, difference_y);
    constexpr double kAcceleration = 6000.0;
    const double max_change = kAcceleration * seconds;
    double move_x = 0.0;
    double move_y = 0.0;
    if (difference <= max_change) {
      const double acceleration_seconds = difference / kAcceleration;
      const double target_seconds = seconds - acceleration_seconds;
      move_x = (velocity_x_ + difference_x * 0.5) * acceleration_seconds +
               target_x * target_seconds;
      move_y = (velocity_y_ + difference_y * 0.5) * acceleration_seconds +
               target_y * target_seconds;
      velocity_x_ = target_x;
      velocity_y_ = target_y;
    } else {
      const double scale = max_change / difference;
      const double change_x = difference_x * scale;
      const double change_y = difference_y * scale;
      move_x = (velocity_x_ + change_x * 0.5) * seconds;
      move_y = (velocity_y_ + change_y * 0.5) * seconds;
      velocity_x_ += change_x;
      velocity_y_ += change_y;
    }

    fraction_x_ += move_x;
    fraction_y_ += move_y;
    const auto whole_x = static_cast<std::int32_t>(std::trunc(fraction_x_));
    const auto whole_y = static_cast<std::int32_t>(std::trunc(fraction_y_));
    fraction_x_ -= whole_x;
    fraction_y_ -= whole_y;
    return {whole_x, whole_y};
  }

  void reset() noexcept {
    velocity_x_ = 0.0;
    velocity_y_ = 0.0;
    fraction_x_ = 0.0;
    fraction_y_ = 0.0;
  }

 private:
  static constexpr std::uint64_t kMaxFrameNs = 50'000'000;
  double velocity_x_ = 0.0;
  double velocity_y_ = 0.0;
  double fraction_x_ = 0.0;
  double fraction_y_ = 0.0;
};

}  // namespace imperivm::platform