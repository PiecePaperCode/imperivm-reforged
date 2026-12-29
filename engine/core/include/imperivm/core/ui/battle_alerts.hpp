#pragma once

#include <algorithm>
#include <cstdint>
#include <map>
#include <utility>

#include "imperivm/core/sim/system.hpp"

namespace imperivm::core::ui {

/// Local alert history, independent of the lifetime of the overview marker.
class BattleAlerts {
 public:
  static constexpr sim::GameTime kQuietPeriod = 10'000;

  /// Returns true for the first contact at a front. Recent contacts keep the
  /// front active as it moves or as different units and buildings take hits.
  [[nodiscard]] bool record(sim::Point at, sim::GameTime now, int radius) {
    if (now != sampled_at_) {
      std::erase_if(contacts_, [now](const auto& entry) {
        return now - entry.second.time >= kQuietPeriod;
      });
      sampled_at_ = now;
    }
    const auto active = std::any_of(contacts_.begin(), contacts_.end(), [&](const auto& entry) {
      const auto& position = entry.second.position;
      const auto dx = static_cast<std::int64_t>(at.x) - position.x;
      const auto dy = static_cast<std::int64_t>(at.y) - position.y;
      return dx * dx + dy * dy <= static_cast<std::int64_t>(radius) * radius;
    });
    // One recent contact per small patch of terrain bounds the history even
    // when hundreds of units exchange blows on the same front.
    contacts_[{at.x / kContactCell, at.y / kContactCell}] = {at, now};
    return !active;
  }

  void clear() { contacts_.clear(); }

 private:
  static constexpr int kContactCell = 128;
  struct Contact {
    sim::Point position;
    sim::GameTime time = 0;
  };
  std::map<std::pair<int, int>, Contact> contacts_;
  sim::GameTime sampled_at_ = 0;
};

}  // namespace imperivm::core::ui
