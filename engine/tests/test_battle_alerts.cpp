#include "imperivm/core/ui/battle_alerts.hpp"
#include "test.hpp"

using imperivm::core::ui::BattleAlerts;

TEST(battle_alerts_keep_an_ongoing_front_quiet_and_alert_for_a_second_front) {
  BattleAlerts alerts;
  constexpr int radius = 1000;
  CHECK(alerts.record({1000, 1000}, 0, radius));
  for (int t = 1500; t <= 30'000; t += 1500) {
    CHECK(!alerts.record({1000 + t / 10, 1000}, t, radius));
    if (t == 4500) CHECK(alerts.record({1000, 3200}, t, radius));
    if (t > 4500) CHECK(!alerts.record({1050, 3200}, t, radius));
  }
}

TEST(battle_alerts_allow_a_new_fight_at_the_same_location_after_a_lull) {
  BattleAlerts alerts;
  constexpr int radius = 1000;
  CHECK(alerts.record({1000, 1000}, 0, radius));
  CHECK(!alerts.record({1000, 1000}, 8900, radius));
  CHECK(alerts.record({1000, 1000}, 8900 + BattleAlerts::kQuietPeriod, radius));
  alerts.clear();
  CHECK(alerts.record({1000, 1000}, 1, radius));
}
