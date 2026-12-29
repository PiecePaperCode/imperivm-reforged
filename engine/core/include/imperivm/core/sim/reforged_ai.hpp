#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string_view>

#include "imperivm/core/sim/player.hpp"
#include "imperivm/core/sim/system.hpp"

namespace imperivm::core::sim {

class CommandBar;
class GameSession;
class World;

/// Handle a landing reserved by the Reforged AI. Returns false for retail AI transports.
bool apply_reforged_transport(World& world, ObjectId ship);

/// Cap the shipped sparring scripts at the computer player's current goal.
std::int32_t reforged_sparring_limit(World& world, ObjectId actor, std::int32_t unlocked);

/// A managed enchantress's current lesson goal, or zero for normal teaching.
std::int32_t reforged_teaching_limit(World& world, ObjectId teacher, ObjectId pupil);

/// Integer-only policy values for the deterministic Reforged computer player.
struct ReforgedAiParams {
  std::int32_t tick_interval = 10000;
  std::int32_t attack_army_size = 50;
  std::int32_t attack_strength_percent = 90;
  std::int32_t retreat_strength_percent = 37;
  std::int32_t defend_radius = 850;
  std::int32_t gold_reserve = 1200;
  std::int32_t train_weight = 100;
  std::int32_t upgrade_weight = 45;
  std::int32_t max_queued_trains = 4;
  std::int32_t village_scout_limit = 3;
};

struct ReforgedAiStats {
  std::uint64_t decisions = 0;
  std::uint64_t buildings = 0;
  std::uint64_t train_rows = 0;
  std::uint64_t train_attempts = 0;
  std::uint64_t train_queued = 0;
  std::uint64_t upgrades_queued = 0;
  std::uint64_t army_units_seen = 0;
  std::uint64_t enemy_targets = 0;
  std::uint64_t army_orders = 0;
};

struct ReforgedActionScore {
  std::int32_t foolishness = 100;
  bool allowed = false;
};

/// Score an offensive action from 0 (sound) to 100 (foolish).
[[nodiscard]] ReforgedActionScore reforged_action_score(
    std::int32_t available_soldiers, std::int64_t friendly_power, std::int64_t defender_power,
    std::int32_t minimum_soldiers, std::int32_t required_strength_percent) noexcept;

enum class ReforgedArmyTask : std::int32_t {
  none = 0,
  train,
  defend,
  hold,
  conquer_village,
  defend_fort,
  siege_fort,
  siege_city,
  return_to_base,
};

inline constexpr std::array<ReforgedArmyTask, 8> kReforgedArmyTasks{
    ReforgedArmyTask::train,
    ReforgedArmyTask::defend,
    ReforgedArmyTask::hold,
    ReforgedArmyTask::conquer_village,
    ReforgedArmyTask::defend_fort,
    ReforgedArmyTask::siege_fort,
    ReforgedArmyTask::siege_city,
    ReforgedArmyTask::return_to_base,
};

/// Difficulty is the player's Reforged AI level: 0 easy, 1 normal, 2 hard.
[[nodiscard]] ReforgedAiParams reforged_params(std::int32_t difficulty) noexcept;
[[nodiscard]] bool is_reforged_ai_profile(std::string_view profile) noexcept;

[[nodiscard]] bool is_neural_ai_profile(std::string_view profile) noexcept;
inline constexpr std::uint8_t kNeuralLobbyDifficulty = 6;
// Keep the original policy as a residual so saved models can still be used.
inline constexpr std::size_t kNeuralBaseInputs = 8;
inline constexpr std::size_t kNeuralHidden = 6;
inline constexpr std::size_t kNeuralOutputs = 7;
inline constexpr std::size_t kNeuralBaseWeights =
    (kNeuralBaseInputs + 1) * kNeuralHidden + (kNeuralHidden + 1) * kNeuralOutputs;
inline constexpr std::size_t kNeuralInputs = 32;
inline constexpr std::size_t kNeuralMapHidden = 24;
inline constexpr std::size_t kNeuralMapHidden2 = 16;
inline constexpr std::size_t kNeuralMapOutputs = kNeuralOutputs + 1;
inline constexpr std::size_t kNeuralMapWeights = kNeuralBaseWeights +
    (kNeuralInputs + 1) * kNeuralMapHidden +
    (kNeuralMapHidden + 1) * kNeuralMapHidden2 +
    (kNeuralMapHidden2 + 1) * kNeuralMapOutputs;
inline constexpr std::size_t kNeuralActionWidth = 16;
using NeuralActionInputs = std::array<std::int32_t, kNeuralActionWidth>;
inline constexpr std::size_t kNeuralActionWeights = kNeuralMapWeights +
    (kNeuralActionWidth + 1) * kNeuralMapHidden +
    (kNeuralMapHidden + 1) * kNeuralMapHidden2 + kNeuralMapHidden2 + 1;
// The zero suffix preserves archived networks bit-for-bit. New policies use
// smooth activations and a trainable correction for the logistics of a march.
inline constexpr std::size_t kMarchFeatures = 6;
inline constexpr std::size_t kMarchWeights = kNeuralActionWeights + 1 + kMarchFeatures;
// Keep the original prefix so archived opponents can run unchanged in the same match.
using StrategicMap = std::array<std::int32_t, 32 + 16 * 8 + 8 * 8>;
using StrategicOutput = std::array<std::int32_t, 7 + 3 + 16>;
// Fixed point strategic actor. The last input is the constant bias.
using PolicyState = std::array<std::int32_t, 251>;
using PolicyScores = std::array<std::int32_t, 12>;
using PolicyHead = std::array<std::int16_t, (18 + 32) * PolicyState{}.size() + 18 * 32>;
PolicyScores policy_scores(const PolicyHead&, const PolicyState&, bool army = false) noexcept;
using CampaignInputs = std::array<std::int32_t, 64>;
inline constexpr std::size_t kCampaignOffset = kMarchWeights + 1 +
    (StrategicMap{}.size() + 1) * 96 + 97 * 48 + 49 * StrategicOutput{}.size();
// Keep every previous matrix at its saved offset. The phase columns feed
// the same 96 neurons as the map and the clock (minutes minus 60).
inline constexpr std::size_t kPhaseOffset = kCampaignOffset + 65 * 32 + 33 * 16 + 17;
inline constexpr std::size_t kSupplyOffset = kPhaseOffset + 96 * 3;
using NeuralWeights = std::array<std::int16_t, kSupplyOffset + 9>;
[[nodiscard]] constexpr int game_phase(int minutes) noexcept {
  return minutes < 20 ? 0 : minutes < 60 ? 1 : 2;
}
[[nodiscard]] bool neural_requests_food(const NeuralWeights&, int shortage, int low_fraction,
                                        int distance, bool siege, int minutes, int size) noexcept;
[[nodiscard]] StrategicOutput neural_strategy(const NeuralWeights&, const StrategicMap&) noexcept;
[[nodiscard]] int neural_campaign(const NeuralWeights&, const CampaignInputs&) noexcept;
struct StrategicView;
struct MarchEstimate {
  int food_seconds;
  int travel_seconds;
  int siege_seconds;
  int return_seconds;
  bool village;
  bool supplied;
};
[[nodiscard]] int neural_march(const NeuralWeights& weights, MarchEstimate march) noexcept;
using NeuralInputs = std::array<std::int32_t, kNeuralInputs>;

void initialize_neural_map_weights(NeuralWeights& weights) noexcept;
void initialize_neural_action_weights(NeuralWeights& weights) noexcept;
[[nodiscard]] std::int32_t neural_action(const NeuralWeights& weights, const NeuralActionInputs& inputs) noexcept;
[[nodiscard]] ReforgedAiParams neural_policy(const NeuralWeights& weights, const NeuralInputs& inputs) noexcept;
[[nodiscard]] std::int32_t neural_objective(const NeuralWeights& weights, const NeuralInputs& inputs) noexcept;

/// A lockstep-safe player that manages production, local defence and attacks
/// entirely from synchronized world state.
class ReforgedAi {
 public:
  explicit ReforgedAi(GameSession& session);
  ~ReforgedAi();
  ReforgedAi(const ReforgedAi&) = delete;
  ReforgedAi& operator=(const ReforgedAi&) = delete;

  /// The number of computer seats currently assigned to this player.
  [[nodiscard]] std::size_t start() const noexcept;

  /// Override one seat's policy parameters.
  void set_params(PlayerId player, const ReforgedAiParams& params) noexcept;
  [[nodiscard]] ReforgedAiParams params(PlayerId player) const noexcept;
  void set_neural_weights(PlayerId player, const NeuralWeights& weights);
  [[nodiscard]] ReforgedAiStats stats(PlayerId player) const noexcept;
  [[nodiscard]] ReforgedArmyTask army_task(ObjectId unit) const noexcept;

  using PlanningTask = std::function<void()>;
  /// The host may run the pure planning job alongside production. Both jobs
  /// must finish before returning. Core and headless callers can run inline.
  using PlanningExecutor = std::function<void(const PlanningTask&, const PlanningTask&)>;
  void set_planning_executor(PlanningExecutor executor);

  /// Make deterministic decisions when a game-time interval boundary passes.
  void tick(GameTime now, std::int32_t elapsed);

 private:
  GameSession* session_;
  PlanningExecutor planning_executor_;
  std::unique_ptr<CommandBar> command_bar_;
  std::array<ReforgedAiParams, kPlayerCount> overrides_{};
  std::array<bool, kPlayerCount> has_override_{};
  std::array<std::unique_ptr<NeuralWeights>, kPlayerCount> neural_overrides_{};
  [[nodiscard]] const NeuralWeights* tactics_for(PlayerId player) const noexcept;
  std::array<ReforgedAiStats, kPlayerCount> stats_{};

  void produce(PlayerId player, const ReforgedAiParams& params, const NeuralInputs& strategic_inputs, const StrategicView& view);
  void command_army(PlayerId player, const ReforgedAiParams& params, GameTime now,
                    const std::array<std::int64_t, kPlayerCount>& rival_danger,
                    const NeuralInputs& strategic_inputs, const StrategicView& view);
};

}  // namespace imperivm::core::sim
