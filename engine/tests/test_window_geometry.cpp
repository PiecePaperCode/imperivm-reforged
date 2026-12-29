#include "imperivm/platform/window_geometry.hpp"
#include "test.hpp"

using namespace imperivm::platform;

TEST(retail_resolution_indices_are_stable_and_modern_sizes_are_appended) {
  CHECK(kWindowResolutions.size() == 14);
  CHECK((window_size_for_resolution(0) == WindowSize{1024, 768}));
  CHECK((window_size_for_resolution(7) == WindowSize{1920, 1200}));
  CHECK((window_size_for_resolution(8) == WindowSize{2560, 1080}));
  CHECK((window_size_for_resolution(13) == WindowSize{3840, 2160}));
  CHECK((window_size_for_resolution(-1) == WindowSize{1024, 768}));
  CHECK((window_size_for_resolution(14) == WindowSize{1024, 768}));
}

TEST(window_size_is_limited_to_the_usable_display_without_changing_the_preference) {
  const WindowSize requested = window_size_for_resolution(13);
  CHECK((fit_window_to_usable_area(requested, 1920, 1040) == WindowSize{1848, 1040}));
  CHECK((fit_window_to_usable_area({2560, 1080}, 1920, 1000) == WindowSize{1920, 810}));
  CHECK((requested == WindowSize{3840, 2160}));
  CHECK(fit_window_to_usable_area(requested, 0, 0) == requested);
  CHECK(fit_window_to_usable_area({}, 1920, 1040) == WindowSize{});
}

TEST(camera_edge_pan_reports_all_four_directions_and_diagonals) {
  CHECK((camera_edge_pan(0, 300, 800, 600, 8, 12, true, true) == CameraPan{-12, 0}));
  CHECK((camera_edge_pan(799, 300, 800, 600, 8, 12, true, true) == CameraPan{12, 0}));
  CHECK((camera_edge_pan(400, 0, 800, 600, 8, 12, true, true) == CameraPan{0, -12}));
  CHECK((camera_edge_pan(400, 599, 800, 600, 8, 12, true, true) == CameraPan{0, 12}));
  CHECK((camera_edge_pan(0, 0, 800, 600, 8, 12, true, true) == CameraPan{-8, -8}));
}

TEST(mission_camera_flags_block_player_camera_input_independently) {
  CHECK(camera_input_allowed(false, false));
  CHECK(!camera_input_allowed(true, false));
  CHECK(!camera_input_allowed(false, true));
  CHECK(!camera_input_allowed(true, true));
}

TEST(camera_edge_pan_slows_toward_the_inner_edge) {
  CHECK((camera_edge_pan(24, 200, 800, 600, 48, 12, true, true) == CameraPan{-3, 0}));
}

TEST(camera_edge_input_is_graded_and_limits_diagonal_speed) {
  const CameraEdgeInput left = camera_edge_input(0.0F, 200.0F, 800, 600, 48, true, true);
  const CameraEdgeInput halfway = camera_edge_input(24.0F, 200.0F, 800, 600, 48, true, true);
  const CameraEdgeInput corner = camera_edge_input(0.0F, 0.0F, 800, 600, 48, true, true);
  CHECK((left == CameraEdgeInput{-1.0F, 0.0F}));
  CHECK(halfway.x < 0.0F && halfway.x > -1.0F);
  CHECK(std::hypot(corner.x, corner.y) <= 1.0F);
  CHECK((camera_edge_input(799.0F, 300.0F, 800, 600, 48, true, true).x == 1.0F));
  CHECK((camera_edge_input(400.0F, 599.0F, 800, 600, 48, true, true).y == 1.0F));
}

TEST(camera_edge_input_over_a_hud_button_scrolls_down_only_at_the_last_row) {
  CHECK((camera_edge_input(400.0F, 590.0F, 800, 600, 48, true, true, true) ==
         CameraEdgeInput{0.0F, 0.0F}));
  CHECK((camera_edge_input(400.0F, 599.0F, 800, 600, 48, true, true, true) ==
         CameraEdgeInput{0.0F, 1.0F}));
  CHECK(camera_edge_input(0.0F, 590.0F, 800, 600, 48, true, true, true).x < 0.0F);
  CHECK(camera_edge_input(400.0F, 590.0F, 800, 600, 48, true, true).y > 0.0F);
  CHECK((camera_edge_input(400.0F, 599.0F, 800, 600, 48, true, true) ==
         CameraEdgeInput{0.0F, 1.0F}));
}

TEST(camera_edge_input_stops_outside_the_window_without_focus_or_when_disabled) {
  CHECK(camera_edge_input(0.0F, 0.0F, 800, 600, 48, false, true) == CameraEdgeInput{});
  CHECK(camera_edge_input(0.0F, 0.0F, 800, 600, 48, true, false) == CameraEdgeInput{});
  CHECK(camera_edge_input(-1.0F, 0.0F, 800, 600, 48, true, true) == CameraEdgeInput{});
  CHECK(camera_edge_input(800.0F, 0.0F, 800, 600, 48, true, true) == CameraEdgeInput{});
  CHECK(camera_edge_input(0.0F, 0.0F, 0, 600, 48, true, true) == CameraEdgeInput{});
  CHECK(camera_edge_input(0.0F, 0.0F, 800, 600, 0, true, true) == CameraEdgeInput{});
  CHECK(camera_edge_input(0.0F, 50.0F, 1, 100, 48, true, true).x == 0.0F);
  CHECK(camera_edge_input(0.0F, 50.0F, 2, 100, 48, true, true).x == -1.0F);
}

TEST(camera_edge_motion_is_refresh_rate_independent_and_uses_scroll_speed) {
  const auto moved_in_one_second = [](int frame_rate, int max_speed) {
    CameraEdgeMotion motion;
    CameraPan total;
    std::uint64_t previous_frame_ns = 0;
    const std::uint64_t frame_count = static_cast<std::uint64_t>(frame_rate);
    for (std::uint64_t frame = 1; frame <= frame_count; ++frame) {
      const std::uint64_t frame_ns = frame * 1'000'000'000 / frame_count;
      const CameraPan moved = motion.advance({1.0F, 0.0F}, frame_ns - previous_frame_ns, max_speed);
      total.dx += moved.dx;
      total.dy += moved.dy;
      previous_frame_ns = frame_ns;
    }
    return total;
  };

  const CameraPan at_30_hz = moved_in_one_second(30, 1080);
  CHECK(at_30_hz == moved_in_one_second(60, 1080));
  CHECK(at_30_hz == moved_in_one_second(120, 1080));
  CHECK(moved_in_one_second(30, 1200).dx > moved_in_one_second(30, 600).dx);
}

TEST(camera_edge_motion_accelerates_from_rest_without_full_speed_frame_jumps) {
  CameraEdgeMotion motion;
  const CameraPan first = motion.advance({1.0F, 0.0F}, 16'666'667, 1200);
  const CameraPan second = motion.advance({1.0F, 0.0F}, 16'666'667, 1200);
  const CameraPan third = motion.advance({1.0F, 0.0F}, 16'666'667, 1200);
  CHECK(first.dx == 0);
  CHECK(second.dx >= 2 && second.dx <= 4);
  CHECK(third.dx > second.dx);
}

TEST(camera_edge_motion_resets_on_exit_and_reversal_and_caps_stall_time) {
  CameraEdgeMotion motion;
  (void)motion.advance({1.0F, 0.0F}, 50'000'000, 1200);
  CHECK(motion.advance({}, 16'000'000, 1200) == CameraPan{});
  CHECK(motion.advance({-1.0F, 0.0F}, 16'000'000, 1200).dx <= 0);

  (void)motion.advance({1.0F, 0.0F}, 50'000'000, 1200);
  CHECK(motion.advance({1.0F, 0.0F}, 1'000'000'000, 1200).dx <= 60);
}

TEST(camera_edge_pan_stops_without_focus_during_modal_screens_and_outside_the_window) {
  CHECK((camera_edge_pan(2, 2, 800, 600, 8, 12, false, true) == CameraPan{}));
  CHECK((camera_edge_pan(2, 2, 800, 600, 8, 12, true, false) == CameraPan{}));
  CHECK((camera_edge_pan(-1, 2, 800, 600, 8, 12, true, true) == CameraPan{}));
  CHECK((camera_edge_pan(800, 2, 800, 600, 8, 12, true, true) == CameraPan{}));
  CHECK((camera_edge_pan(2, 2, 800, 600, 0, 12, true, true) == CameraPan{}));
}