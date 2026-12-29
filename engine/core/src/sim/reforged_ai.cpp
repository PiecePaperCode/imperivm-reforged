#include "imperivm/core/sim/reforged_ai.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <span>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "imperivm/core/sim/ai.hpp"
#include "imperivm/core/sim/boarding.hpp"
#include "imperivm/core/sim/cmdbar.hpp"
#include "imperivm/core/sim/combat.hpp"
#include "imperivm/core/sim/command.hpp"
#include "imperivm/core/sim/economy.hpp"
#include "imperivm/core/sim/env.hpp"
#include "imperivm/core/sim/feeder.hpp"
#include "imperivm/core/sim/fog.hpp"
#include "imperivm/core/sim/match.hpp"
#include "imperivm/core/sim/hero.hpp"
#include "imperivm/core/sim/movement.hpp"
#include "imperivm/core/sim/orders.hpp"
#include "imperivm/core/sim/player_host.hpp"
#include "imperivm/core/sim/session.hpp"
#include "imperivm/core/sim/siege_fire.hpp"
#include "imperivm/core/sim/settlement.hpp"
#include "imperivm/core/sim/world_host.hpp"

namespace imperivm::core::sim {
namespace {

[[nodiscard]] std::int64_t distance_squared(Point a, Point b) noexcept {
  const std::int64_t dx = static_cast<std::int64_t>(a.x) - b.x;
  const std::int64_t dy = static_cast<std::int64_t>(a.y) - b.y;
  return dx * dx + dy * dy;
}

[[nodiscard]] Point unit_position(World& world, const WorldObject& object) {
  if (object.state.holder == kNoObject) return object.state.position;
  if (held_by_carrier(world, object.id)) return kHeldPosition;
  return unit_pos_rh(world, object.id);
}

[[nodiscard]] std::int32_t bounded(std::int32_t value, std::int32_t minimum,
                                   std::int32_t maximum) noexcept {
  return std::clamp(value, minimum, maximum);
}

[[nodiscard]] std::int64_t strength(const CombatSystem& combat, const Combatant& unit) {
  const std::int32_t max_health = std::max(1, combat.max_health_of(unit));
  const std::int32_t damage = std::max(1, combat.attack_of(unit));
  return std::max<std::int64_t>(1, static_cast<std::int64_t>(damage + 2) *
                                      std::max(1, unit.health) / max_health);
}

bool inherits(const ClassGraph& graph, ClassIndex index, std::string_view name) {
  const auto base = graph.lookup(name);
  if (base == kNoClass || index == kNoClass) return false;
  const auto lineage = graph.ancestry(index);
  return std::ranges::find(lineage, base) != lineage.end();
}

std::string_view recruit_key(const CommandDef& def) {
  auto name = std::string_view(def.param).substr(0, def.param.find(','));
  while (!name.empty() && name.front() == ' ') name.remove_prefix(1);
  while (!name.empty() && name.back() == ' ') name.remove_suffix(1);
  return name;
}

ClassIndex recruit_class(const World& world, const CommandDef& def) {
  if (!def.train_command || def.method.find("trainpeasant") != std::string::npos ||
      def.name.find("trainpeasant") != std::string::npos) return kNoClass;
  const ClassGraph* graph = world.class_graph();
  if (graph == nullptr) return kNoClass;
  const auto name = recruit_key(def);
  const auto index = graph->lookup(name);
  if (index == kNoClass) return kNoClass;
  if (inherits(*graph, index, "Military") || inherits(*graph, index, "BaseMage") ||
      inherits(*graph, index, "Hero")) return index;
  const auto native = std::string_view(graph->at(index).cpp_class);
  return graph->lookup("Military") == kNoClass &&
         (native.find("Unit") != std::string_view::npos || native.find("Hero") != std::string_view::npos)
             ? index : kNoClass;
}

bool is_mage(const World& world, ClassIndex index) {
  const auto* graph = world.class_graph();
  return graph != nullptr && inherits(*graph, index, "BaseMage");
}

constexpr int kEliteResearch = 800;

std::map<std::string_view, int> military_research_priorities(const World& world,
                                                            const ResearchCatalog& catalog) {
  std::map<std::string_view, int> priorities;
  const auto* graph = world.class_graph();
  for (const auto& research : catalog.all()) {
    int priority = 0;
    if (graph != nullptr && inherits(*graph, graph->lookup(research.records), "Military")) {
      // The forges price equipment by tier. Save for the largest unlocks
      // once there are enough troops to cover the wait.
      priority = kEliteResearch + std::clamp(research.cost_gold / 20, 0, 300);
    } else if (std::ranges::any_of(research.assigns, [](const ResearchAssignment& effect) {
                 return effect.key == "maxtrainlevel";
               })) {
      priority = research.records == "Training" ? 710 : 550;
    } else if (research.records == "Fights" || research.records == "Gladiator Shows") {
      priority = 680;
    } else if (std::ranges::any_of(research.assigns, [](const ResearchAssignment& effect) {
                 return effect.key.starts_with("levels/") || effect.key == "BarrackTrainTimeDecrease";
               })) {
      priority = 500;
    }
    priorities[research.name] = priority;
  }
  // Carry a desired upgrade's priority back through its positive prerequisites.
  // This covers, for example, Carthaginian Dark Rituals before Sacred Legion.
  bool changed;
  do {
    changed = false;
    for (const auto& research : catalog.all()) {
      const auto priority = priorities[research.name];
      if (priority <= kEliteResearch) continue;
      for (const auto& requirement : research.requires_) {
        if (requirement.negated) continue;
        for (const auto& prerequisite : catalog.all()) {
          if (prerequisite.scope != requirement.scope || prerequisite.records != requirement.name) continue;
          auto& previous = priorities[prerequisite.name];
          if (previous < priority - 1) {
            previous = priority - 1;
            changed = true;
          }
        }
      }
    }
  } while (changed);
  return priorities;
}

struct Army {
  std::vector<ObjectId> units;
  std::int64_t power = 0;
  std::int64_t x = 0;
  std::int64_t y = 0;

  [[nodiscard]] Point centre() const noexcept {
    if (units.empty()) return {};
    const auto count = static_cast<std::int64_t>(units.size());
    return Point{static_cast<std::int32_t>(x / count), static_cast<std::int32_t>(y / count)};
  }
};

[[nodiscard]] Army collect_army(World& world, const CombatSystem& combat,
                                PlayerId owner, Point centre, std::int32_t radius,
                                bool local_only, bool include_garrisons = true,
                                bool include_passengers = false) {
  Army army;
  const std::int64_t radius_squared = static_cast<std::int64_t>(radius) * radius;
  const auto* graph = world.class_graph();
  const auto military = graph == nullptr ? kNoClass : graph->lookup("Military");
  const auto mage = graph == nullptr ? kNoClass : graph->lookup("BaseMage");
  for (const WorldObject& object : world.objects()) {
    if (object.internal != InternalKind::none || !object.state.flags.is_unit ||
        object.state.flags.unspawned || object.state.flags.no_ai || object.state.flags.commands_disabled ||
        object.state.health <= 0 ||
        object.state.owner != owner) {
      continue;
    }
    if (!include_garrisons && object.state.is_held()) continue;
    const Point position = unit_position(world, object);
    if ((position == kHeldPosition && !include_passengers) ||
        (local_only && distance_squared(position, centre) > radius_squared)) {
      continue;
    }
    const Combatant* unit = combat.find(object.id);
    const bool support = mage != kNoClass && world.class_is_a(object.id, mage);
    if (unit == nullptr || !unit->alive || (!support && combat.attack_of(*unit) <= 0) ||
        combat.profile(object.class_index).water_unit ||
        (object.object != nullptr && object.object->is_a(NativeClass::ship))) continue;
    if (military != kNoClass && !object.state.flags.is_hero && !world.class_is_a(object.id, military) &&
        !support) continue;
    army.units.push_back(object.id);
    army.power += strength(combat, *unit);
    army.x += position.x;
    army.y += position.y;
  }
  return army;
}

[[nodiscard]] bool eligible_computer(const World& world, PlayerId player) noexcept {
  const PlayerSetup& setup = world.players().setup(player);
  if (player >= kNeutralWildlife || setup.control != PlayerControl::computer ||
      !is_reforged_ai_profile(setup.ai_script)) return false;
  const auto* match = match_system_of(world);
  return match == nullptr || match->outcome(player) != MatchOutcome::lost;
}

constexpr std::string_view kVillageScout = "Reforged scout";
constexpr std::string_view kRecall = "Reforged rally";
constexpr std::string_view kCampaignMarch = "Reforged march";
constexpr std::string_view kCampaignOutpost = "Reforged campaign outpost";
constexpr std::string_view kOutpostReserve = "Reforged outpost reserve";
constexpr std::int64_t kCompanyMarchThresholdSquared = 500LL * 500;
constexpr std::string_view kDefenseFort = "Reforged defense fort";
constexpr std::string_view kArmyTask = "Reforged army task";
constexpr std::string_view kWatchPositionX = "Reforged watch position x";
constexpr std::string_view kWatchPositionY = "Reforged watch position y";
constexpr std::string_view kWatchProgressAt = "Reforged watch progress at";
constexpr std::string_view kWatchOrder = "Reforged watch order";
constexpr std::string_view kReturnTarget = "Reforged return target";
constexpr GameTime kStrandedTimeout = 30000;
constexpr std::int32_t kMilitaryLimit = 500;
constexpr std::int32_t kCompanyLimit = 10;
constexpr std::string_view kSiegeApproach = "Reforged siege approach";
constexpr std::string_view kBreachApproach = "Reforged breach approach";
constexpr std::string_view kBreachCrossing = "Reforged breach crossing";
constexpr std::string_view kBreachAttempt = "Reforged breach attempt";
constexpr std::string_view kHeroEscape = "Reforged hero escape";
constexpr std::string_view kTrainingGoal = "Reforged training goal";
constexpr std::string_view kDrillLevel = "Reforged drill level";
constexpr std::string_view kCompanyDrillStart = "Reforged company drill start";
constexpr std::string_view kTrainingTown = "Reforged training town";
constexpr std::string_view kTeachingLevel = "Reforged teaching level";
constexpr std::string_view kTrainingTeacher = "Reforged training teacher";
constexpr std::string_view kNavalLeader = "Reforged transport leader";
constexpr std::string_view kNavalTarget = "Reforged transport target";
constexpr std::string_view kNavalShip = "Reforged transport ship";
constexpr std::string_view kNavalStarted = "Reforged transport started";
constexpr std::string_view kNavalShore = "Reforged transport shore";
constexpr std::string_view kNavalPickupX = "Reforged transport pickup x";
constexpr std::string_view kNavalPickupY = "Reforged transport pickup y";
constexpr std::string_view kNavalOrigin = "Reforged transport origin";
constexpr GameTime kTransportLegTimeout = 360000;

const Command* active_order(const CommandSystem& commands, ObjectId unit) {
  const auto* queue = commands.find(unit);
  return queue == nullptr ? nullptr : queue->running();
}

bool idle_or_default_move(const Command* order) {
  return order == nullptr || order->verb == "idle" ||
         (order->verb == "move" && order->arg_kind == CommandArgKind::none);
}

bool send_to_point(World& world, CommandSystem& commands, ObjectId unit,
                   std::string_view verb, Point destination, ObjectId target = kNoObject,
                   std::string_view name = kVillageScout) {
  const auto* running = active_order(commands, unit);
  if (running != nullptr && running->verb == verb && running->point == destination &&
      running->object == target) return false;
  Command next;
  next.arg_kind = CommandArgKind::point;
  next.point = destination;
  next.object = target;  // The script receives the point. The AI also tracks its objective.
  if (target != kNoObject) next.name = name;
  return commands.set_command(world, unit, verb, next) != 0;
}

bool send_to_object(World& world, CommandSystem& commands, ObjectId unit,
                    std::string_view verb, ObjectId target) {
  const auto* running = active_order(commands, unit);
  if (running != nullptr && running->verb == verb && running->object == target) return false;
  Command next;
  next.arg_kind = CommandArgKind::object;
  next.object = target;
  return commands.set_command(world, unit, verb, next) != 0;
}

LsaId land_area(const World& world, Point point) {
  const auto& areas = world.lsa();
  const LsaId area = areas.at_or_near(point);
  return areas.water(area) ? kNoLsa : area;
}

Point landing_point(World& world, LsaId sea, LsaId land, Point near,
                    std::size_t passengers, bool pickup = false) {
  const auto& areas = world.lsa();
  if (!areas.water(sea) || land == kNoLsa) return kHeldPosition;
  const auto* movement = movement_system(world);
  if (movement == nullptr) return kHeldPosition;
  constexpr std::int32_t step = 64;
  constexpr std::int32_t reach = 160;
  Point best = kHeldPosition;
  std::int64_t nearest = std::numeric_limits<std::int64_t>::max();
  std::vector<Point> ashore;
  for (std::int32_t y = 40; y < areas.slot_rows() * kLsaSlotSize; y += step) {
    for (std::int32_t x = 40; x < areas.slot_columns() * kLsaSlotSize; x += step) {
      const Point here{x, y};
      const auto distance = distance_squared(here, near);
      if (distance >= nearest || areas.at(here) != sea || !movement->grid().passable_3x3(here)) continue;
      for (const Point offset : {Point{-reach, 0}, Point{reach, 0}, Point{0, -reach}, Point{0, reach}}) {
        if (areas.at({x + offset.x, y + offset.y}) != land) continue;
        (void)unboarding_points(world, here, ashore);
        std::erase_if(ashore, [&](Point point) { return areas.at(point) != land; });
        const bool in_boarding_range = !pickup || std::ranges::any_of(ashore, [&](Point point) {
          return distance_squared(point, here) < 125LL * 125;
        });
        if (ashore.size() >= passengers && in_boarding_range) {
          nearest = distance;
          best = here;
        }
        break;
      }
    }
  }
  return best;
}

bool live_owned(const World& world, ObjectId id, PlayerId player) {
  const auto* object = world.state(id);
  return object != nullptr && object->owner == player && object->health > 0 &&
         !object->flags.unspawned;
}

bool sea_connects(const LsaPartition& areas, LsaId sea, LsaId from, LsaId to) {
  const auto adjacent = areas.neighbours(sea);
  return areas.water(sea) && std::ranges::find(adjacent, from) != adjacent.end() &&
         std::ranges::find(adjacent, to) != adjacent.end();
}

void fund_transport(World& world, EconomySystem& economy, CommandSystem& commands,
                    CommandBar& bar, const Settlement& yard, const CommandDef& ship,
                    std::int32_t reserve) {
  if (commands.command_count_named(yard.anchor, ship.name) != 0) return;
  const auto dock = yard.anchor;
  if (yard.gold() >= ship.cost_gold) {
    (void)bar.press_ai(yard.owner, ship.name, std::span<const ObjectId>(&dock, 1), {});
    return;
  }

  std::int32_t shortfall = ship.cost_gold - yard.gold();
  for (const auto& carrier : world.objects()) {
    if (carrier.state.cargo <= 0 || carrier.state.cargo_resource != static_cast<int>(Resource::gold) ||
        !live_owned(world, carrier.id, yard.owner)) continue;
    const auto* order = active_order(commands, carrier.id);
    if (order != nullptr && order->verb == "unload" && order->object == dock) {
      shortfall -= std::min(shortfall, carrier.state.cargo);
      if (shortfall == 0) return;
    }
  }

  const Point dock_door = enter_point_near(world, dock, world.resolve_position(dock), false);
  const LsaId dock_land = land_area(world, dock_door);
  if (dock_land == kNoLsa) return;
  const auto* graph = world.class_graph();
  const auto bank = graph == nullptr ? kNoClass : graph->lookup("ROutpost");
  const Settlement* source = nullptr;
  std::int32_t amount = 0;
  std::tuple<bool, std::int64_t> best{};
  for (const auto& town : economy.settlements().all()) {
    if ((!town.is_outpost() && !town.is_stronghold()) ||
        !live_owned(world, town.anchor, yard.owner)) continue;
    const auto position = world.resolve_position(town.anchor);
    if (land_area(world, position) != dock_land) continue;
    const auto minimum = town.is_stronghold() ? reserve :
        bank != kNoClass && world.class_is_a(town.anchor, bank) ?
            economy.rules().outpost_required_gold : 0;
    if (town.gold() <= minimum) continue;
    const auto score = std::tuple{town.is_stronghold(), distance_squared(position, dock_door)};
    if (source != nullptr && score >= best) continue;
    source = &town;
    amount = std::min(shortfall, town.gold() - minimum);
    best = score;
  }
  if (source == nullptr) return;
  const auto source_id = source->id;
  const auto before = source->gold();
  const auto carrier = make_mule(world, source_id, Resource::gold, amount, /*boat=*/false);
  if (carrier != kNoObject && send_to_object(world, commands, carrier, "unload", dock)) return;
  if (const auto* current = economy.find(source_id); current != nullptr && current->gold() < before) {
    (void)economy.deposit(source_id, Resource::gold, before - current->gold());
  }
  if (carrier != kNoObject) destroy_object(commands.scheduler(), world, carrier);
}

bool request_transport(World& world, EconomySystem& economy, CommandSystem& commands,
                       CommandBar& bar, const HeroRecord& army, ObjectId leader,
                       PlayerId player, LsaId from, LsaId to, const Settlement& target,
                       std::int32_t reserve) {
  auto* environment = env_of(world);
  if (environment == nullptr) return false;
  auto& env = environment->env();
  const auto seats = army.army.size() + 1;
  const Point position = unit_pos_rh(world, leader);
  ObjectId selected_ship = kNoObject;
  LsaId selected_sea = kNoLsa;
  std::int64_t nearest = std::numeric_limits<std::int64_t>::max();
  for (const auto& boat : world.objects()) {
    if (boat.object == nullptr || !boat.object->is_a(NativeClass::ship) ||
        !live_owned(world, boat.id, player) || boat.state.flags.building ||
        env.read_object(EnvScope::for_building(boat.id), kNavalLeader) != kNoObject ||
        !idle_or_default_move(active_order(commands, boat.id)) ||
        world.boarding().count(boat.id) != 0 || units_on_board(world, boat.id) != 0 ||
        class_int(world, boat, "max_units_to_board") < static_cast<int>(seats)) continue;
    LsaId sea = world.lsa().at_or_near(boat.state.position);
    Point at = boat.state.position;
    if (boat.state.is_held()) {
      const auto* dock = economy.settlements().for_object(boat.state.holder);
      if (dock == nullptr || !dock->is_shipyard() || dock->owner != player) continue;
      sea = central_water_lsa(world, *dock);
      at = world.resolve_position(dock->anchor);
    }
    const auto distance = distance_squared(position, at);
    if (!sea_connects(world.lsa(), sea, from, to) || distance >= nearest) continue;
    selected_ship = boat.id;
    selected_sea = sea;
    nearest = distance;
  }

  if (selected_ship != kNoObject) {
    const auto scope = EnvScope::for_building(selected_ship);
    const auto pickup = landing_point(world, selected_sea, from, position, seats, /*pickup=*/true);
    if (pickup == kHeldPosition) return false;
    (void)commands.kill_command(world, leader);
    env.write_object(scope, kNavalLeader, leader);
    env.write_object(scope, kNavalTarget, target.anchor);
    env.write_int(scope, kNavalStarted, static_cast<std::int32_t>(world.time()));
    env.write_int(scope, kNavalPickupX, pickup.x);
    env.write_int(scope, kNavalPickupY, pickup.y);
    env.write_int(scope, kNavalOrigin, from);
    env.write_object(EnvScope::for_building(leader), kNavalShip, selected_ship);
    return true;
  }

  const auto* build = commands.table().find("buildship");
  if (build == nullptr) return false;
  const Settlement* yard = nullptr;
  nearest = std::numeric_limits<std::int64_t>::max();
  for (const auto& town : economy.settlements().all()) {
    if (!town.is_shipyard() || town.warehouse.max_gold < build->cost_gold ||
        !live_owned(world, town.anchor, player)) continue;
    const auto sea = central_water_lsa(world, town);
    if (!sea_connects(world.lsa(), sea, from, to)) continue;
    if (commands.command_count_named(town.anchor, build->name) != 0) return false;
    const bool launching = std::ranges::any_of(world.objects(), [&](const auto& boat) {
      return boat.object != nullptr && boat.object->is_a(NativeClass::ship) &&
             boat.state.flags.building && live_owned(world, boat.id, player) &&
             world.lsa().at_or_near(boat.state.position) == sea;
    });
    if (launching) return false;
    const auto distance = distance_squared(position, world.resolve_position(town.anchor));
    if (distance >= nearest) continue;
    yard = &town;
    nearest = distance;
  }
  if (yard != nullptr) fund_transport(world, economy, commands, bar, *yard, *build, reserve);
  return false;
}

void clear_naval_order(EnvStore& env, AiSystem& ai, ObjectId ship, ObjectId leader) {
  const auto scope = EnvScope::for_building(ship);
  (void)env.erase(scope, kNavalLeader);
  (void)env.erase(scope, kNavalTarget);
  (void)env.erase(scope, kNavalStarted);
  (void)env.erase(scope, kNavalShore);
  (void)env.erase(scope, kNavalPickupX);
  (void)env.erase(scope, kNavalPickupY);
  (void)env.erase(scope, kNavalOrigin);
  (void)env.erase(EnvScope::for_building(leader), kNavalShip);
  ai.clear_ship_transport(ship);
}

void service_naval_boarding(World& world, CommandSystem& commands, const HeroSystem& heroes) {
  auto* environment = env_of(world);
  auto* ai = ai_system_of(world);
  if (environment == nullptr || ai == nullptr) return;
  auto& env = environment->env();
  std::vector<std::pair<ObjectId, ObjectId>> orders;
  for (const auto& entry : env.entries()) {
    if (entry.key == kNavalLeader) {
      orders.emplace_back(entry.scope.id, env_parse_object(entry.value));
    }
  }
  for (const auto [ship, leader] : orders) {
    const auto scope = EnvScope::for_building(ship);
    const auto* boat = world.state(ship);
    const auto* captain = world.state(leader);
    const auto* army = heroes.hero(leader);
    const auto origin = env.read_int(scope, kNavalOrigin);
    if (boat == nullptr || captain == nullptr || army == nullptr || boat->owner != captain->owner ||
        boat->health <= 0 || captain->health <= 0) {
      if (boat != nullptr && boat->health > 0 && origin != kNoLsa) {
        (void)unboard_all(world, ship, origin);
      }
      clear_naval_order(env, *ai, ship, leader);
      world.mutable_boarding().clear(ship);
      continue;
    }
    const Point pickup{env.read_int(scope, kNavalPickupX), env.read_int(scope, kNavalPickupY)};
    const auto shore_area = env.read_int(scope, kNavalShore);
    const bool timed_out = world.time() - env.read_int(scope, kNavalStarted) >= kTransportLegTimeout;
    if (shore_area != kNoLsa) {
      if (timed_out && shore_area != origin) {
        // Return the company to its pickup shore if the far coast has
        // become inaccessible.
        env.write_int(scope, kNavalShore, origin);
        (void)env.erase(scope, kNavalTarget);
        ai->set_ship_transport(ship, "move", pickup);
        (void)commands.set_command(world, ship, "aitransport", Command{});
      }
      continue;
    }
    if (!timed_out && (boat->is_held() || distance_squared(boat->position, pickup) > 16LL * 16)) {
      if (commands.command_name(ship, 0) != "aitransport") {
        ai->set_ship_transport(ship, "move", pickup);
        (void)commands.set_command(world, ship, "aitransport", Command{});
      }
      continue;
    }

    const auto passengers = passengers_of(world, ship);
    const auto aboard = [&](ObjectId unit) {
      return std::ranges::find(passengers, unit) != passengers.end() ||
             !live_owned(world, unit, captain->owner);
    };
    if (!aboard(leader) || !std::ranges::all_of(army->army, aboard)) {
      if (!timed_out) {
        // Keep the ship at the rendezvous. The normal gangplank command
        // walks each unit aboard without starting a second pickup order.
        const auto embark = [&](ObjectId unit) {
          if (aboard(unit)) return;
          auto* passenger = world.find(unit);
          if (passenger == nullptr) return;
          const auto* order = active_order(commands, unit);
          if (order != nullptr && order->verb == "boardshipcommon" && order->object == ship) return;
          (void)world.mutable_boarding().notify(ship, unit);
          passenger->state.ship_to_board = ship;
          if (!send_to_object(world, commands, unit, "boardshipcommon", ship)) {
            world.mutable_boarding().cancel(ship, unit);
          }
        };
        embark(leader);
        for (const auto unit : army->army) embark(unit);
        continue;
      }
    } else {
      const auto target = env.read_object(scope, kNavalTarget);
      const Point destination = world.resolve_position(target);
      const auto sea = world.lsa().at_or_near(boat->position);
      const auto area = land_area(world, destination);
      const auto shore = landing_point(world, sea, area,
                                      destination, passengers.size());
      if (shore != kHeldPosition) {
        env.write_int(scope, kNavalShore, area);
        env.write_int(scope, kNavalStarted, static_cast<std::int32_t>(world.time()));
        ai->set_ship_transport(ship, "advance", shore);
        if (commands.set_command(world, ship, "aitransport", Command{}) != 0) continue;
      }
    }
    clear_naval_order(env, *ai, ship, leader);
    world.mutable_boarding().clear(ship);
    (void)commands.set_command(world, ship, "idle", Command{});
    (void)unboard_all(world, ship, origin);
  }
}

ObjectId tunnel_to(const World& world, LsaId from, LsaId to) {
  if (from == kNoLsa || to == kNoLsa || from == to) return kNoObject;
  struct Step { LsaId area; ObjectId entrance; };
  std::vector<Step> reached{{from, kNoObject}};
  for (std::size_t i = 0; i < reached.size(); ++i) {
    const auto step = reached[i];
    for (const auto& mouth : world.objects()) {
      if (mouth.state.teleport_destination == kNoObject || mouth.state.health <= 0 ||
          mouth.state.flags.unspawned || land_area(world, mouth.state.position) != step.area) continue;
      const auto* exit = world.find(mouth.state.teleport_destination);
      if (exit == nullptr || exit->state.health <= 0 || exit->state.flags.unspawned) continue;
      const LsaId next = land_area(world, exit->state.position);
      if (next == kNoLsa || std::ranges::any_of(reached, [next](Step old) { return old.area == next; })) continue;
      const ObjectId entrance = step.entrance == kNoObject ? mouth.id : step.entrance;
      if (next == to) return entrance;
      reached.push_back({next, entrance});
    }
  }
  return kNoObject;
}

constexpr std::string_view kSiegeEngine = "Reforged Siege Engine";
constexpr std::string_view kSiegeGate = "Reforged Siege Gate";
constexpr std::string_view kRecallCrew = "Reforged Recall Crew";

struct DeployableCompany {
  std::int32_t soldiers = 0;
  std::int64_t power = 0;
};

DeployableCompany assess_deployable_company(World& world, const CombatSystem& combat,
                                             const HeroSystem& heroes, EconomySystem& economy,
                                             const EnvStore* environment, ObjectId leader_id,
                                             const HeroRecord& company, ObjectId objective_anchor) {
  DeployableCompany force;
  const auto* leader = world.find(leader_id);
  if (leader == nullptr || leader->state.health <= 0 || leader->state.flags.unspawned ||
      leader->state.flags.hidden || leader->state.flags.in_air || held_by_carrier(world, leader_id)) {
    return force;
  }
  const auto* captain = combat.find(leader_id);
  if (captain != nullptr && captain->alive) force.power += strength(combat, *captain);
  for (const ObjectId id : company.army) {
    const auto* member = world.find(id);
    const auto* fighter = combat.find(id);
    if (member == nullptr || fighter == nullptr || !fighter->alive || member->state.owner != leader->state.owner ||
        !member->state.flags.is_unit || member->state.health <= 0 || member->state.flags.unspawned ||
        member->state.flags.hidden || member->state.flags.in_air || held_by_carrier(world, id)) continue;
    if (member->state.is_held()) {
      if (!leader->state.is_held() || member->state.holder != leader->state.holder) continue;
    } else if (leader->state.is_held() ||
               distance_squared(unit_position(world, *leader), unit_position(world, *member)) >
                   1200LL * 1200) {
      continue;
    }
    ++force.soldiers;
    force.power += strength(combat, *fighter);
  }

  if (objective_anchor != kNoObject && environment != nullptr) {
    const auto scope = EnvScope::for_building(leader_id);
    const auto gate_id = static_cast<ObjectId>(environment->read_int(scope, kSiegeGate));
    const auto* gate = world.find(gate_id);
    const auto* objective = gate == nullptr ? nullptr : economy.settlements().for_object(gate->settlement);
    const auto engine_id = static_cast<ObjectId>(environment->read_int(scope, kSiegeEngine));
    const auto* engine = world.find(engine_id);
    const auto* engine_settlement = engine == nullptr ? nullptr : economy.settlements().for_object(engine_id);
    if (objective != nullptr && objective->anchor == objective_anchor && engine_settlement != nullptr &&
        engine->state.owner == leader->state.owner) {
      const auto* commands = command_system(world);
      for (const auto& crew : world.objects()) {
        const ObjectId id = crew.id;
        if (id == leader_id || crew.state.owner != leader->state.owner ||
            !crew.state.flags.is_unit || crew.state.health <= 0 || crew.state.flags.unspawned ||
            crew.state.flags.hidden || crew.state.flags.in_air || heroes.is_hero(id)) continue;
        // Builders detach when they start walking to the site. Count them
        // through the handoff from the company to the engine's holder.
        const auto* order = commands == nullptr ? nullptr : active_order(*commands, id);
        const bool boarding = !crew.state.is_held() && order != nullptr &&
                              order->verb == "build_catapult" && order->object == engine_id;
        const bool inside_engine = crew.state.holder == engine_settlement->holder.object;
        const bool attached = heroes.hero_of(id) == leader_id;
        // During disband, reattached crew are still in the engine until the
        // exit script lets them out. The field roster did not count them yet.
        if (inside_engine ? attached && leader->state.holder == crew.state.holder
                          : !boarding || attached) continue;
        const auto* fighter = combat.find(id);
        if (fighter == nullptr || !fighter->alive) continue;
        ++force.soldiers;
        force.power += strength(combat, *fighter);
      }
    }
  }
  return force;
}

ReforgedActionScore score_company_for_objective(World& world, const CombatSystem& combat,
                                                const HeroSystem& heroes, EconomySystem& economy,
                                                const EnvStore* environment, ObjectId leader_id,
                                                const HeroRecord& company, const Settlement& objective,
                                                std::int64_t defender_power,
                                                const ReforgedAiParams& policy) {
  const auto force = assess_deployable_company(world, combat, heroes, economy, environment, leader_id,
                                               company, objective.anchor);
  const auto minimum = objective.is_stronghold() || objective.is_shipyard() ? 10 : 1;
  return reforged_action_score(force.soldiers, force.power, defender_power, minimum,
                               policy.attack_strength_percent);
}

void set_army_task(EnvStore& env, ObjectId unit, ReforgedArmyTask task) {
  env.write_int(EnvScope::for_building(unit), kArmyTask, static_cast<std::int32_t>(task));
}

std::int32_t order_signature(const Command* order) {
  if (order == nullptr) return 0;
  std::uint32_t hash = 2166136261u;
  const auto add = [&](std::uint32_t value) {
    for (int i = 0; i < 4; ++i) {
      hash ^= value & 0xffu;
      hash *= 16777619u;
      value >>= 8;
    }
  };
  const auto add_text = [&](std::string_view text) {
    for (const char character : text) {
      hash ^= static_cast<unsigned char>(character);
      hash *= 16777619u;
    }
  };
  add_text(order->verb);
  add_text(order->name);
  add(static_cast<std::uint32_t>(order->object));
  add(static_cast<std::uint32_t>(order->arg_kind));
  add(static_cast<std::uint32_t>(order->point.x));
  add(static_cast<std::uint32_t>(order->point.y));
  return static_cast<std::int32_t>(hash & 0x7fffffffu);
}

bool breached(const WorldObject& gate) {
  return gate.state.health <= 0 || gate.state.damage_state >= 3;
}

bool occupied_outpost(World& world, const Settlement& fort) {
  return fort.is_outpost() && std::ranges::any_of(fort.holder.units, [&](ObjectId id) {
    const auto* unit = world.state(id);
    return unit != nullptr && unit->health > 0 && unit->flags.is_unit && unit->owner == fort.owner;
  });
}

struct TowerThreat {
  Point position;
  std::int32_t reach;
};

std::vector<TowerThreat> siege_towers(const World& world, const CombatSystem& combat,
                                     const EconomySystem& economy, PlayerId player, Point gate) {
  std::vector<TowerThreat> towers;
  const auto* graph = world.class_graph();
  const auto tower_class = graph == nullptr ? kNoClass : graph->lookup("Tower");
  if (tower_class == kNoClass) return towers;
  for (const auto& building : world.objects()) {
    const auto& state = building.state;
    if (!state.flags.is_building || state.health <= 0 || state.flags.unspawned ||
        !world.players().is_enemy(player, state.owner) ||
        !world.class_is_a(building.id, tower_class)) continue;
    const auto* town = economy.settlements().for_object(building.settlement);
    if (town == nullptr || settlement_fire_rate(world, *town, combat.constants().base_fire_rate) <= 0) continue;
    const auto profile = combat.profile(building.class_index);
    const auto reach = profile.range + profile.radius;
    const auto scan = static_cast<std::int64_t>(reach) + 2200;
    if (distance_squared(state.position, gate) < scan * scan) towers.push_back({state.position, reach});
  }
  return towers;
}

bool outside_tower_range(std::span<const TowerThreat> towers, Point at, std::int32_t clearance) {
  return std::ranges::none_of(towers, [&](const TowerThreat& tower) {
    const auto reach = static_cast<std::int64_t>(tower.reach) + clearance;
    return distance_squared(at, tower.position) <= reach * reach;
  });
}

enum class ArmyAction : std::size_t {
  engage, advance, capture, siege, scout, infantry, ranged, support, training
};

struct ActionObservation {
  int advantage = 0;
  int soldiers = 0;
  int threats = 0;
  int distance = 0;
  int tower_safety = 0;
  int health = 0;
  int readiness = 0;
  int demand = 0;
};

int action_value(const NeuralWeights& weights, ArmyAction action, const ActionObservation& at) {
  NeuralActionInputs inputs{at.advantage, at.soldiers, at.threats, at.distance,
                            at.tower_safety, at.health, at.readiness, at.demand};
  // A production training decision uses no combat or recruitment role bit.
  // Keep the existing input layout so old checkpoints can learn this choice.
  if (action != ArmyAction::training) inputs[8 + static_cast<std::size_t>(action)] = 48;
  return neural_action(weights, inputs);
}

int strength_advantage(std::int64_t friendly, std::int64_t hostile) {
  return static_cast<int>((friendly - hostile) * 64 / std::max<std::int64_t>(1, friendly + hostile));
}

int travel_cost(Point from, Point to) {
  return static_cast<int>(std::min<std::int64_t>(64, isqrt(distance_squared(from, to)) / 55));
}

int tower_clearance(std::span<const TowerThreat> towers, Point position) {
  std::int64_t clearance = 640;
  for (const auto& tower : towers) {
    clearance = std::min(clearance, isqrt(distance_squared(position, tower.position)) - tower.reach);
  }
  return static_cast<int>(std::clamp<std::int64_t>(clearance / 10, -64, 64));
}

struct SiegePositions {
  Point army = kHeldPosition;
  Point engine = kHeldPosition;
};

SiegePositions siege_positions(World& world, const CombatProfile& engine, Point gate, Point hall,
                               Point leader, LsaId area, std::span<const TowerThreat> towers) {
  const auto* movement = movement_system(world);
  if (movement == nullptr || engine.range <= engine.min_range) return {};
  const auto& grid = movement->grid();
  const Point outward{gate.x - hall.x, gate.y - hall.y};
  Point radial{leader.x - gate.x, leader.y - gate.y};
  const auto dot = [](Point a, Point b) { return 1LL * a.x * b.x + 1LL * a.y * b.y; };
  if (radial == Point{} || dot(radial, outward) <= 0) radial = outward;
  if (radial == Point{}) radial = {1, 0};
  const auto max_shot = engine.range + engine.radius - 20;
  const auto min_shot = engine.min_range + engine.radius + 20;
  for (const auto angle : {0, 20, -20, 40, -40, 60, -60, 80, -80, 110, -110}) {
    const Point bearing = rotate_degrees(set_length(radial, 1024), angle);
    if (outward != Point{} && dot(bearing, outward) <= 0) continue;
    const auto offset = set_length(bearing, max_shot);
    const Point gun{gate.x + offset.x, gate.y + offset.y};
    if (distance_squared(gate, gun) < 1LL * min_shot * min_shot ||
        world.lsa().at(gun) != area || !grid.passable_3x3(gun) ||
        !outside_tower_range(towers, gun, engine.radius + 50)) continue;
    // Leave room for the front ranks and for the formation's arrival tolerance.
    for (const auto step : {420, 565, 710}) {
      const auto rear = set_length(bearing, max_shot + step);
      const Point army{gate.x + rear.x, gate.y + rear.y};
      if (world.lsa().at(army) != area || !grid.passable_3x3(army) ||
          !grid.line_is_clear(army, gun) || !outside_tower_range(towers, army, 390)) continue;
      return {army, gun};
    }
  }
  return {};
}

// The saved record keeps ownership of the engine and objective until the
// stock disband order has walked the crew back out of the holder.
bool service_siege(World& world, CommandSystem& commands, EconomySystem& economy,
                   HeroSystem& heroes, EnvStore& env, ObjectId leader_id, bool recall = false,
                   const ReforgedAiParams* policy = nullptr) {
  const auto scope = EnvScope::for_building(leader_id);
  const auto engine_id = static_cast<ObjectId>(env.read_int(scope, kSiegeEngine));
  if (engine_id == kNoObject) return false;
  const auto* engine = world.find(engine_id);
  const auto* leader = world.find(leader_id);
  if (engine == nullptr || engine->state.health <= 0) {
    env.erase(scope, kSiegeEngine);
    env.erase(scope, kRecallCrew);
    return false;
  }

  const auto gate_id = static_cast<ObjectId>(env.read_int(scope, kSiegeGate));
  const auto* gate = world.find(gate_id);
  const auto* set = economy.settlements().for_object(engine_id);
  if (set == nullptr) return false;
  const auto owner = engine->state.owner;
  const bool can_rejoin = leader != nullptr && leader->state.health > 0 && leader->state.owner == owner;
  const auto* objective = gate == nullptr ? nullptr : economy.settlements().for_object(gate->settlement);
  const bool fort_siege = objective != nullptr && objective->is_outpost() && objective->anchor == gate_id;
  const bool needs_bombardment = gate != nullptr && (fort_siege ?
      gate->state.health > 0 && (occupied_outpost(world, *objective) ||
                                  !economy.is_valid_capture_target(world, objective->id)) : !breached(*gate));
  if (!recall && policy != nullptr && needs_bombardment &&
      world.players().is_enemy(owner, gate->state.owner)) {
    const auto* company = heroes.hero(leader_id);
    const auto* combat = combat_system_of(world);
    if (objective == nullptr || company == nullptr || !can_rejoin || combat == nullptr) {
      recall = true;
    } else if (!fort_siege) {
      const auto guard = collect_army(world, *combat, objective->owner,
                                      world.resolve_position(objective->anchor),
                                      policy->defend_radius, true);
      if (!score_company_for_objective(world, *combat, heroes, economy, &env,
              leader_id, *company, *objective, guard.power, *policy).allowed) {
        recall = true;
      }
    }
  }
  if (!recall && env.read_int(scope, kRecallCrew) == 0 &&
      can_rejoin && needs_bombardment &&
      world.players().is_enemy(owner, gate->state.owner)) {
    if (engine->state.flags.built && !set->holder.units.empty() &&
        engine->state.catapult_target != gate_id) {
      (void)send_to_object(world, commands, engine_id, "attack", gate_id);
    }
    return true;
  }

  if (env.read_int(scope, kRecallCrew) == 0) {
    const Point rally = can_rejoin ? unit_position(world, *leader) : engine->state.position;
    for (const auto member : set->holder.units) {
      const auto* soldier = world.find(member);
      if (can_rejoin && soldier != nullptr && soldier->state.owner == owner && soldier->state.health > 0 &&
          heroes.hero_of(member) == kNoObject && !heroes.army_full(leader_id)) {
        (void)heroes.attach(world, member, leader_id);
      }
    }
    // Recall anyone still walking to the unfinished engine, too.
    std::vector<ObjectId> incoming;
    for (const auto& soldier : world.objects()) {
      if (!soldier.state.flags.is_unit || soldier.state.health <= 0 ||
          soldier.state.owner != owner || soldier.state.holder == set->holder.object) continue;
      const auto* order = active_order(commands, soldier.id);
      if (order != nullptr && order->verb == "build_catapult" && order->object == engine_id) {
        incoming.push_back(soldier.id);
      }
    }
    for (const auto member : incoming) {
      if (can_rejoin && heroes.hero_of(member) == kNoObject && !heroes.army_full(leader_id)) {
        (void)heroes.attach(world, member, leader_id);
      }
      (void)send_to_point(world, commands, member, "move", rally);
    }
    if (!set->holder.units.empty()) {
      if (commands.set_command(world, engine_id, "disband", Command{}) == 0) return true;
      env.write_int(scope, kRecallCrew, 1);
      return true;
    }
  }

  if (!set->holder.units.empty()) return true;
  env.erase(scope, kSiegeEngine);
  env.erase(scope, kRecallCrew);
  return false;
}

constexpr std::string_view kFieldEngagement = "Reforged field engagement";

struct FieldFighter {
  Point position;
  ObjectId id;
  ObjectId hero;
  PlayerId owner;
  LsaId area;
  std::int32_t sight;
  std::int64_t power;
  bool outside;
};

struct FieldContact {
  ObjectId hero;
  ObjectId enemy;
  Point observer;
  std::int64_t distance;
  std::int64_t enemy_power = 0;
};

struct TerritorySnapshot {
  Point position;
  PlayerId owner;
  bool stronghold;
};

using Hostilities = std::array<std::array<bool, kPlayerCount>, kPlayerCount>;

std::vector<FieldContact> find_field_contacts(std::span<const FieldFighter> fighters,
                                              const Hostilities& enemies,
                                              const std::array<bool, kPlayerCount>& active) {
  std::map<ObjectId, FieldContact> nearest;
  std::vector<const FieldFighter*> by_x;
  for (const auto& fighter : fighters) {
    if (fighter.outside) by_x.push_back(&fighter);
  }
  std::ranges::sort(by_x, {}, [](const FieldFighter* f) { return f->position.x; });

  for (const auto& observer : fighters) {
    if (observer.hero == kNoObject || !active[observer.owner] || observer.sight <= 0) continue;
    const auto first = std::ranges::lower_bound(by_x, observer.position.x - observer.sight, {},
                                               [](const FieldFighter* f) { return f->position.x; });
    const auto last_x = observer.position.x + observer.sight;
    for (auto it = first; it != by_x.end() && (*it)->position.x <= last_x; ++it) {
      const auto& enemy = **it;
      if (enemy.area != observer.area || !enemies[observer.owner][enemy.owner]) continue;
      const auto distance = distance_squared(observer.position, enemy.position);
      const auto sight = static_cast<std::int64_t>(observer.sight);
      if (distance > sight * sight) continue;
      const FieldContact contact{observer.hero, enemy.id, observer.position, distance};
      auto [slot, inserted] = nearest.try_emplace(observer.hero, contact);
      if (!inserted && (distance < slot->second.distance ||
          (distance == slot->second.distance && enemy.id < slot->second.enemy))) {
        slot->second = contact;
      }
    }
  }
  std::map<ObjectId, const FieldFighter*> field;
  for (const auto* unit : by_x) field.emplace(unit->id, unit);
  std::vector<FieldContact> contacts;
  contacts.reserve(nearest.size());
  constexpr std::int32_t radius = 850;
  for (auto& [id, contact] : nearest) {
    const auto hero = field.find(id);
    const auto* opponent = field.at(contact.enemy);
    if (hero == field.end()) continue;
    const auto first = std::ranges::lower_bound(by_x, opponent->position.x - radius, {},
                                               [](const FieldFighter* f) { return f->position.x; });
    for (auto it = first; it != by_x.end() && (*it)->position.x <= opponent->position.x + radius; ++it) {
      const auto& enemy = **it;
      if (enemy.area == opponent->area && enemies[hero->second->owner][enemy.owner] &&
          distance_squared(enemy.position, opponent->position) <= radius * radius) {
        contact.enemy_power += enemy.power;
      }
    }
    contacts.push_back(contact);
  }
  return contacts;
}

std::array<std::int64_t, kPlayerCount> assess_rivals(
    PlayerId player, std::span<const TerritorySnapshot> territory,
    std::span<const FieldFighter> fighters, const Hostilities& enemies) {
  std::vector<Point> homes;
  std::array<std::int64_t, kPlayerCount> assets{}, power{}, pressure{}, distance{};
  distance.fill(32768);
  for (const auto& land : territory) {
    if (land.owner == player && land.stronghold) homes.push_back(land.position);
  }
  for (const auto& land : territory) {
    if (!enemies[player][land.owner]) continue;
    assets[land.owner] += land.stronghold ? 400 : 60;
    for (const auto city : homes) {
      distance[land.owner] = std::min(distance[land.owner], isqrt(distance_squared(city, land.position)));
    }
  }
  for (const auto& fighter : fighters) {
    if (!enemies[player][fighter.owner]) continue;
    power[fighter.owner] += fighter.power;
    if (!fighter.outside) continue;
    for (const auto city : homes) {
      const auto separation = distance_squared(city, fighter.position);
      if (separation >= 3600LL * 3600) continue;
      pressure[fighter.owner] += fighter.power;
      distance[fighter.owner] = std::min(distance[fighter.owner], isqrt(separation));
      break;
    }
  }
  std::array<std::int64_t, kPlayerCount> danger{};
  for (PlayerId enemy = 0; enemy < kNeutralWildlife; ++enemy) {
    danger[enemy] = 4096 * (assets[enemy] + power[enemy] + 2 * pressure[enemy]) /
                    (4096 + distance[enemy]);
  }
  return danger;
}

Point retreat_point(World& world, const EconomySystem* economy, const WorldObject& hero, Point enemy) {
  const auto* movement = movement_system(world);
  if (movement == nullptr || movement->grid().empty()) return kHeldPosition;
  const auto from = hero.state.position;
  const auto area = land_area(world, from);
  if (area == kNoLsa) return kHeldPosition;
  const Point away{from.x - enemy.x, from.y - enemy.y};
  const auto safe = [&](Point point) {
    return world.lsa().at(point) == area && movement->grid().line_is_clear(from, point);
  };

  Point destination = kHeldPosition;
  std::int64_t nearest = std::numeric_limits<std::int64_t>::max();
  if (economy != nullptr) {
    for (const auto& town : economy->settlements().all()) {
      if (town.owner != hero.state.owner || (!town.is_stronghold() && !town.is_outpost())) continue;
      const auto* hall = world.find(town.anchor);
      if (hall == nullptr || hall->state.health <= 0 || hall->state.flags.unspawned) continue;
      const auto position = hall->state.position;
      const auto distance = distance_squared(from, position);
      if (distance < 400LL * 400 || distance >= nearest) continue;
      if (std::int64_t{position.x - from.x} * away.x +
          std::int64_t{position.y - from.y} * away.y <= 0) continue;
      const auto direction = set_length({position.x - from.x, position.y - from.y}, 900);
      const Point rally{from.x + direction.x, from.y + direction.y};
      if (safe(rally)) {
        destination = rally;
        nearest = distance;
      }
    }
  }
  if (destination != kHeldPosition) return destination;

  for (const auto distance : {1050, 700, 400}) {
    const auto offset = set_length(away == Point{} ? Point{0, -1} : away, distance);
    for (const auto angle : {0, 30, -30, 60, -60, 90, -90}) {
      const auto step = rotate_degrees(offset, angle);
      const Point rally{from.x + step.x, from.y + step.y};
      if (safe(rally)) return rally;
    }
  }
  return kHeldPosition;
}

bool travelling(const Command* order) {
  return order != nullptr && (order->verb == "teleport" || order->verb == "boardshiphero" ||
                             order->verb == "boardshipcommon" || order->verb == "boardship" ||
                             order->name == kHeroEscape);
}

}  // namespace

bool apply_reforged_transport(World& world, ObjectId ship) {
  auto* environment = env_of(world);
  auto* ai = ai_system_of(world);
  if (environment == nullptr || ai == nullptr) return false;
  auto& env = environment->env();
  const auto scope = EnvScope::for_building(ship);
  const auto leader = env.read_object(scope, kNavalLeader);
  if (leader == kNoObject) return false;
  const auto& transport = ai->ship_transport(ship);
  const auto position = world.resolve_position(ship);
  if (transport.order.empty() || distance_squared(position, transport.where) > 160LL * 160) return true;
  const auto target = env.read_object(scope, kNavalTarget);
  const auto shore = env.read_int(scope, kNavalShore);
  if (shore == kNoLsa || unboard_all(world, ship, shore) == 0) return true;
  clear_naval_order(env, *ai, ship, leader);
  if (target != kNoObject) env.write_object(EnvScope::for_building(leader), kNavalTarget, target);
  // The hero keeps the company and reassesses the objective from the far
  // shore. Fortified targets still go through the siege planner.
  return true;
}

std::int32_t reforged_sparring_limit(World& world, ObjectId actor, std::int32_t unlocked) {
  // A player can own halls of several nations. Arena research belongs
  // to the player, but must not turn Iberian lessons into duels.
  const auto* graph = world.class_graph();
  const auto* slot = world.find(actor);
  if (slot != nullptr && graph != nullptr && slot->class_index != kNoClass &&
      race_from_name(graph->property(slot->class_index, "race")) == static_cast<int>(Race::iberia)) {
    return 0;
  }
  const auto* object = world.state(actor);
  const auto* environment = env_of(world);
  if (object == nullptr || environment == nullptr || !eligible_computer(world, object->owner)) {
    return unlocked;
  }
  const auto& env = environment->env();
  const auto scope = EnvScope::for_building(actor);
  const auto town = object->flags.is_building ? actor : env.read_object(scope, kTrainingTown);
  if (town == kNoObject || !live_owned(world, town, object->owner)) return unlocked;
  const auto town_scope = EnvScope::for_building(town);
  if (env.find(town_scope, kDrillLevel) == nullptr) return unlocked;
  return std::min(unlocked, env.read_int(town_scope, kDrillLevel));
}

std::int32_t reforged_teaching_limit(World& world, ObjectId teacher, ObjectId pupil) {
  const auto* caster = world.find(teacher);
  const auto* environment = env_of(world);
  const auto* graph = world.class_graph();
  if (caster == nullptr || environment == nullptr || graph == nullptr ||
      !eligible_computer(world, caster->state.owner) ||
      caster->class_index != graph->lookup("IEnchantress")) return 0;
  const auto& env = environment->env();
  const auto town = env.read_object(EnvScope::for_building(teacher), kTrainingTown);
  if (town == kNoObject || !live_owned(world, town, caster->state.owner)) return 0;
  if (pupil != kNoObject &&
      env.read_object(EnvScope::for_building(pupil), kTrainingTown) != town) return 0;
  return env.read_int(EnvScope::for_building(town), kTeachingLevel);
}

ReforgedActionScore reforged_action_score(std::int32_t available_soldiers,
                                          std::int64_t friendly_power,
                                          std::int64_t defender_power,
                                          std::int32_t minimum_soldiers,
                                          std::int32_t required_strength_percent) noexcept {
  if (available_soldiers < std::max(1, minimum_soldiers) || friendly_power <= 0) return {};
  if (defender_power <= 0) return {0, true};

  const auto strength_percent = std::clamp(required_strength_percent, 0, 400);
  const auto whole = defender_power / 100;
  const auto remainder = defender_power % 100;
  const auto tail = (remainder * strength_percent + 99) / 100;
  const auto maximum = std::numeric_limits<std::int64_t>::max();
  const auto base = strength_percent > 0 && whole > maximum / strength_percent
                        ? maximum
                        : whole * strength_percent;
  const auto required_power = base > maximum - tail ? maximum : base + tail;
  if (friendly_power >= required_power) return {0, true};

  std::int32_t relative_strength = 0;
  for (std::int32_t percent = 1; percent <= 100; ++percent) {
    const auto fraction = (required_power / 100) * percent +
                          ((required_power % 100) * percent + 99) / 100;
    if (friendly_power < fraction) break;
    relative_strength = percent;
  }
  return {100 - relative_strength, false};
}

ReforgedAiParams reforged_params(std::int32_t difficulty) noexcept {
  switch (std::clamp(difficulty, 0, 2)) {
    case 0:
      return ReforgedAiParams{10000, 50, 110, 40, 850, 1000, 120, 5, 3};
    case 1:
      return ReforgedAiParams{7000, 50, 90, 37, 1050, 700, 220, 15, 5};
    default:
      return ReforgedAiParams{4000, 50, 72, 32, 1250, 400, 350, 25, 6};
  }
}

static bool profile_matches(std::string_view profile, std::string_view name) noexcept {
  if (profile.size() != name.size()) return false;
  for (std::size_t i = 0; i < profile.size(); ++i) {
    char folded = profile[i];
    if (folded >= 'a' && folded <= 'z') folded = static_cast<char>(folded - 'a' + 'A');
    if (folded != name[i]) return false;
  }
  return true;
}

bool is_neural_ai_profile(std::string_view profile) noexcept {
  return profile_matches(profile, "NEURAL");
}

bool is_reforged_ai_profile(std::string_view profile) noexcept {
  return profile_matches(profile, "REFORGED") || is_neural_ai_profile(profile);
}

namespace {

void neural_layer(const NeuralWeights& weights, std::size_t& index,
                  std::span<const std::int32_t> inputs, std::span<std::int32_t> outputs,
                  int phase = -1) noexcept {
  std::size_t phase_index = kPhaseOffset + static_cast<std::size_t>(std::max(0, phase));
  for (auto& output : outputs) {
    std::int32_t sum = 64 * weights[index++];
    if (phase >= 0) {
      sum += 64 * weights[phase_index];
      phase_index += 3;
    }
    for (const auto input : inputs) sum += std::clamp(input, -64, 64) * weights[index++];
    // Integer softsign keeps lockstep deterministic. Use a smaller
    // denominator for hidden layers to retain sensitivity around zero.
    if (weights[kNeuralActionWeights] != 0) {
      const int scale = outputs.size() >= kNeuralMapHidden2 ? 1536 : 2048;
      output = 64 * sum / (scale + std::abs(sum));
    } else {
      output = std::clamp(sum / 32, -64, 64);
    }
  }
}

auto neural_map_outputs(const NeuralWeights& weights, const NeuralInputs& inputs) noexcept {
  std::size_t index = kNeuralBaseWeights;
  std::array<std::int32_t, kNeuralMapHidden> first{};
  std::array<std::int32_t, kNeuralMapHidden2> second{};
  std::array<std::int32_t, kNeuralMapOutputs> output{};
  neural_layer(weights, index, inputs, first);
  neural_layer(weights, index, first, second);
  neural_layer(weights, index, second, output);
  return output;
}

}  // namespace

StrategicOutput neural_strategy(const NeuralWeights& weights, const StrategicMap& inputs) noexcept {
  StrategicOutput output{};
  if (!weights[kMarchWeights]) return output;
  std::size_t index = kMarchWeights + 1;
  std::array<int, 96> first{};
  std::array<int, 48> second{};
  neural_layer(weights, index, inputs, first, game_phase(inputs[0] + 60));
  neural_layer(weights, index, first, second);
  neural_layer(weights, index, second, output);
  return output;
}

int neural_campaign(const NeuralWeights& weights, const CampaignInputs& inputs) noexcept {
  if (!weights[kMarchWeights]) return 0;
  std::size_t index = kCampaignOffset;
  std::array<int, 32> first{};
  std::array<int, 16> second{};
  std::array<int, 1> output{};
  neural_layer(weights, index, inputs, first);
  neural_layer(weights, index, first, second);
  neural_layer(weights, index, second, output);
  return output[0];
}

PolicyScores policy_scores(const PolicyHead& head, const PolicyState& state, bool army) noexcept {
  // Q13 weights, Q6 activations. Same clipped hidden layer and residual
  // projections as the learner. Legacy exports populate the first 12 rows.
  auto dot = [&](int row) {
    int value = 0;
    auto i = row * state.size();
    for (auto x : state) value += head[i++] * std::clamp(x, -64, 64);
    return value;
  };
  std::array<int, 32> hidden{};
  for (int j = 0; j < 32; ++j)
    hidden[j] = std::clamp((dot(18+j)+4096) >> 13, 0, 64);
  PolicyScores scores{};
  for (int j = 0; j < (army ? 6 : 12); ++j) {
    int row = j + (army ? 12 : 0);
    scores[j] = dot(row);
    auto i = 50 * state.size() + 32 * row;
    for (auto h : hidden) scores[j] += head[i++] * h;
  }
  // A company already at home
  // must be able to choose an objective instead of repeatedly entering.
  if (army && (state[247] != 0 || state[245] < 4)) scores[4] = -1000000000;
  return scores;
}

static constexpr PolicyHead actor{
#include "strategy_head.inc"
};

struct StrategicView {
  PolicyState observation{};
  int intent = 0;
  StrategicMap map{};
  StrategicOutput output{};
  // Indexed by real player even when the global table is sorted by threat.
  std::array<std::array<int, 8>, kPlayerCount> rivals{};
};

namespace {
int sector(Point at, const World& world) {
  const auto axis = [](int v, unsigned extent) {
    return std::clamp(static_cast<int>(4LL * v / std::max(1u, extent)), 0, 3);
  };
  const auto& grid = world.height().extent_x() ? world.height() : world.terrain();
  return 4 * axis(at.y, grid.extent_y()) + axis(at.x, grid.extent_x());
}

// Five 30-second buckets, saved and hashed with the rest of the AI's state.
// Retain raw totals so a change remains visible even on a very rich map.
using Snapshot = std::array<int, 6 + 2 * kPlayerCount>;
void remember(World& world, PlayerId player, GameTime now, const Snapshot& current, StrategicView& view) {
  auto* system = env_of(world);
  if (!system) return;
  auto& store = system->env();
  const auto scope = EnvScope::for_player(player_to_script(player));
  const int epoch = static_cast<int>(now / 30000);
  const auto key = [](int time) { return "Reforged map sample " + std::to_string(time % 5); };
  const auto sample = [&](int time, Snapshot& result) {
    if (time < 0) return false;
    const auto text = store.read_string(scope, key(time));
    if (text.empty()) return false;
    const auto* p = text.data();
    const auto* end = p + text.size();
    int stamp = 0;
    const auto read = [&](int& value) {
      const auto [next, error] = std::from_chars(p, end, value);
      if (error != std::errc{} || next == end || *next != ',') return false;
      p = next + 1;
      return true;
    };
    if (!read(stamp) || stamp != time) return false;
    for (auto& value : result) if (!read(value)) return false;
    return true;
  };
  Snapshot past{};
  if (!sample(epoch, past)) {
    auto encoded = std::to_string(epoch) + ",";
    for (const auto value : current) encoded += std::to_string(value) + ",";
    store.write_string(scope, key(epoch), encoded);
    past = current;
  }
  // Compare snapshots at matching bucket boundaries, never a partial interval.
  const auto latest = past;
  constexpr int divisor[]{100, 50, 2, 2, 1, 1};
  for (int i = 0; i < 3; ++i) {
    if (!sample(epoch - (1 << i), past)) continue;
    for (int j = 0; j < 6; ++j) {
      view.map[14 + 6 * i + j] = (latest[j] - past[j]) / divisor[j];
    }
    if (i != 0) continue;
    for (PlayerId id = 0; id < kNeutralWildlife; ++id) {
      auto& enemy = view.rivals[id];
      const int base = 6 + 2 * id;
      // Positive approach means the visible force is getting closer to home.
      if (latest[base] && past[base]) enemy[6] = (past[base] - latest[base]) / 80;
      enemy[7] = latest[base + 1] - past[base + 1];
    }
  }
}

void observe_strategy(StrategicView& view, World& world, const CombatSystem& combat,
                      const EconomySystem& economy, std::span<const FieldFighter> fighters,
                      PlayerId player, GameTime now, const NeuralWeights& weights,
                      NeuralInputs& inputs, ReforgedAiParams& policy) {
  auto& map = view.map;
  const auto& players = world.players();
  const auto* match = match_system_of(world);
  const bool fog = match && match->rules().fog_of_war;
  std::vector<std::pair<Point, int>> eyes;
  if (fog) {
    for (const auto& obj : world.objects()) {
      const auto& s = obj.state;
      if (obj.sight > 0 && s.health > 0 && !s.flags.unspawned && !s.flags.hidden && !s.is_held() &&
          (s.owner == player || players.in_side_mask(player, s.owner))) eyes.emplace_back(s.position, obj.sight);
    }
  }
  const auto visible = [&](Point point) {
    return !fog || std::ranges::any_of(eyes, [&](const auto& eye) {
      return distance_squared(point, eye.first) <= 1LL * eye.second * eye.second;
    });
  };
  // Each region contains field strength on both sides, villages, forts,
  // cities, friendly provisions, hostile towers and available villages.
  const auto region = [&](Point p) { return map.data() + 32 + 8 * sector(p, world); };
  Snapshot totals{};
  std::vector<Point> homes;
  for (const auto& town : economy.settlements().all()) {
    const auto* anchor = world.state(town.anchor);
    if (!anchor || anchor->health <= 0 || anchor->flags.unspawned) continue;
    const auto at = anchor->position;
    const bool own = town.owner == player;
    if (!own && !visible(at)) continue;
    auto* tile = region(at);
    const int kind = town.is_village() ? 2 : town.is_outpost() ? 3 : town.is_stronghold() ? 4 : 0;
    if (!kind) continue;
    if (own) {
      tile[kind] += 16;
      tile[5] += town.food() / 80;
      totals[0] += town.gold();
      totals[1] += town.food();
      if (kind == 2) ++totals[4];
      if (kind == 3) ++map[5];
      if (kind == 4) homes.push_back(at);
    } else {
      if (kind == 2 && (town.independent() || players.is_enemy(player, town.owner))) tile[7] += 16;
      if (town.owner >= kNeutralWildlife || !players.is_enemy(player, town.owner)) continue;
      tile[kind] -= 16;
      view.rivals[town.owner][kind - 2] += 12;
    }
  }
  const auto* graph = world.class_graph();
  const auto tower = graph ? graph->lookup("Tower") : kNoClass;
  if (tower != kNoClass) {
    for (const auto& obj : world.objects()) {
      const auto& s = obj.state;
      if (s.flags.is_building && s.health > 0 && !s.flags.unspawned && !s.flags.hidden &&
          players.is_enemy(player, s.owner) && world.class_is_a(obj.id, tower) && visible(s.position))
        region(s.position)[6] += 8;
    }
  }
  std::array<std::int64_t, kPlayerCount> distances{};
  const auto* feeder = feeder_of(world);
  int deployed = 0, hungry = 0, enemy_ranged = 0, friendly_ranged = 0;
  for (const auto& unit : fighters) {
    const bool own = unit.owner == player;
    if (!own && (!unit.outside || !players.is_enemy(player, unit.owner) || !visible(unit.position))) continue;
    const auto* obj = world.find(unit.id);
    const bool ranged = obj && combat.profile(obj->class_index).shoots;
    if (own) {
      ++totals[2];
      friendly_ranged += ranged;
      if (!unit.outside) continue;
      ++deployed;
      const auto* ration = feeder ? feeder->find(unit.id) : nullptr;
      hungry += ration && ration->feeds && ration->food * 4 <= ration->max_food;
    } else {
      ++totals[3];
      enemy_ranged += ranged;
      auto& rival = view.rivals[unit.owner];
      ++rival[3];
      rival[4] += ranged;
      std::int64_t nearest = 100000LL * 100000;
      for (const auto home : homes) nearest = std::min(nearest, distance_squared(home, unit.position));
      if (!homes.empty()) distances[unit.owner] += isqrt(nearest);
      if (nearest < 3000LL * 3000) {
        ++rival[5];
        ++totals[5];
      }
    }
    region(unit.position)[own ? 0 : 1] += static_cast<int>(std::max<std::int64_t>(1, unit.power / 12));
  }
  std::vector<PlayerId> opponents;
  for (PlayerId id = 0; id < kNeutralWildlife; ++id) {
    if (!players.is_enemy(player, id)) continue;
    auto& rival = view.rivals[id];
    const int count = rival[3];
    totals[6 + 2 * id] = static_cast<int>(distances[id] / std::max(1, count));
    totals[7 + 2 * id] = count;
    rival[3] = (count + 3) / 4;
    rival[4] = 64 * rival[4] / std::max(1, count);
    if (count || rival[0] || rival[1] || rival[2]) opponents.push_back(id);
  }
  remember(world, player, now, totals, view);
  std::stable_sort(opponents.begin(), opponents.end(), [&](PlayerId a, PlayerId b) {
    const auto danger = [&](PlayerId id) {
      const auto& r = view.rivals[id];
      return 4 * r[5] + r[3] + r[2] + r[6];
    };
    return danger(a) > danger(b);
  });
  for (std::size_t i = 0; i < std::min<std::size_t>(8, opponents.size()); ++i)
    std::ranges::copy(view.rivals[opponents[i]], map.begin() + 160 + i * 8);
  map[0] = now / 60000 - 60;
  map[1] = totals[0] / 400;
  map[2] = totals[1] / 200;
  map[3] = static_cast<int>(homes.size()) * 8;
  map[4] = totals[4] * 4;
  map[5] *= 6;
  map[6] = totals[2] / 8;
  map[7] = deployed / 8;
  map[8] = totals[3] / 16;
  map[9] = totals[5];
  map[10] = 64 * hungry / std::max(1, deployed);
  map[11] = 64 * friendly_ranged / std::max(1, totals[2]);
  map[12] = 64 * enemy_ranged / std::max(1, totals[3]);
  map[13] = static_cast<int>(opponents.size()) * 8;
  inputs[0] = map[0];
  inputs[6] = std::clamp((totals[3] / 2 - deployed) / 4, -64, 64);
  policy = neural_policy(weights, inputs);
  view.output = neural_strategy(weights, map);
  // Frozen champion features plus the current map. The game always uses
  // integer argmax.
  PolicyState state{};
  std::ranges::copy(map, state.begin());
  std::ranges::copy(view.output, state.begin() + map.size());
  state.back() = 64;
  for (auto& x : state) x = std::clamp(x, -64, 64);
  view.observation = state;
  {
    const auto scores = policy_scores(actor, state);
    view.intent = static_cast<int>(std::max_element(scores.begin(), scores.end()) - scores.begin());
  }
  auto& out = view.output;
  switch (view.intent) {
    case 1: out[6] += 45; out[0] -= 20; break;  // villages
    case 2: out[0] -= 48; out[1] -= 50; break;  // assault
    case 3: out[0] += 48; out[1] += 35; out[5] += 48; break;  // muster
    case 4: out[3] += 60; out[1] += 35; break;  // defend
    case 5: out[4] += 45; out[2] -= 40; break;  // upgrades
    case 6: case 7: case 8: out[7 + view.intent - 6] += 55; out[5] += 30; break;
    case 9: out[6] += 15; out[1] -= 20; break;  // forts
    case 10: out[0] += 32; out[1] -= 35; break;  // siege
    case 11: out[1] += 60; out[6] += 25; break;  // consolidate
    default: break;
  }
  policy.attack_army_size = bounded(policy.attack_army_size + out[0] / 2, 18, 50);
  policy.attack_strength_percent = bounded(policy.attack_strength_percent + out[1], 50, 135);
  policy.gold_reserve = bounded(policy.gold_reserve + 15 * out[2], 75, 1400);
  policy.defend_radius = bounded(policy.defend_radius + 10 * out[3], 610, 1890);
  policy.upgrade_weight = bounded(policy.upgrade_weight + out[4], 5, 60);
  policy.max_queued_trains = bounded(policy.max_queued_trains + out[5] / 12, 3, 10);
  policy.village_scout_limit = bounded(policy.village_scout_limit + out[6] / 10, 1, 8);
}
}  // namespace

void initialize_neural_map_weights(NeuralWeights& weights) noexcept {
  // Preserve the earlier policy and give the new layers a starting behavior.
  // Offense initially favors short approaches, support and nearby resources.
  constexpr auto first = kNeuralBaseWeights;
  constexpr auto second = first + (kNeuralInputs + 1) * kNeuralMapHidden;
  constexpr auto last = second + (kNeuralMapHidden + 1) * kNeuralMapHidden2;
  for (std::size_t i = 0; i < kNeuralMapHidden; ++i) {
    weights[first + i * (kNeuralInputs + 1) + i + 1] = 32;
  }
  for (std::size_t i = 0; i < kNeuralMapHidden2; ++i) {
    weights[second + i * (kNeuralMapHidden + 1) + i + 1] = 32;
  }
  for (std::size_t i = 0; i < 8; ++i) {
    weights[first + (i + 8) * (kNeuralInputs + 1) + i + 25] = 16;
    weights[second + (i + 8) * (kNeuralMapHidden + 1) + i + 17] = 16;
  }
  constexpr std::array<std::int16_t, 8> preference{-18, 12, -22, 6, 8, 8, 7, 10};
  constexpr auto objective = last + kNeuralOutputs * (kNeuralMapHidden2 + 1);
  std::copy(preference.begin(), preference.end(), weights.begin() + objective + 9);
}

void initialize_neural_action_weights(NeuralWeights& weights) noexcept {
  constexpr auto first = kNeuralMapWeights;
  constexpr auto second = first + (kNeuralActionWidth + 1) * kNeuralMapHidden;
  constexpr auto output = second + (kNeuralMapHidden + 1) * kNeuralMapHidden2;
  for (std::size_t i = 0; i < kNeuralActionWidth; ++i) {
    weights[first + i * (kNeuralActionWidth + 1) + i + 1] = 32;
    weights[second + i * (kNeuralMapHidden + 1) + i + 1] = 32;
  }
  constexpr std::array<std::int16_t, kNeuralActionWidth> preferences{
      20, 6, -12, -10, 12, 6, 10, 14, 15, 20, 23, 22, 22, 10, 10, 10};
  std::ranges::copy(preferences, weights.begin() + output + 1);
}

std::int32_t neural_action(const NeuralWeights& weights, const NeuralActionInputs& inputs) noexcept {
  std::size_t index = kNeuralMapWeights;
  std::array<std::int32_t, kNeuralMapHidden> first{};
  std::array<std::int32_t, kNeuralMapHidden2> second{};
  std::array<std::int32_t, 1> output{};
  neural_layer(weights, index, inputs, first);
  neural_layer(weights, index, first, second);
  neural_layer(weights, index, second, output);
  return output[0];
}

int neural_march(const NeuralWeights& weights, MarchEstimate march) noexcept {
  if (!weights[kNeuralActionWeights]) return 0;
  const int remaining = march.food_seconds - march.travel_seconds - march.siege_seconds;
  const std::array<int, kMarchFeatures> features{
      march.food_seconds / 4, -march.travel_seconds / 4, -march.siege_seconds / 2,
      (remaining - march.return_seconds) / 3, march.village ? 48 : 0, march.supplied ? 48 : 0};
  int sum = 0;
  for (std::size_t i = 0; i < features.size(); ++i)
    sum += weights[kNeuralActionWeights + 1 + i] * std::clamp(features[i], -64, 64);
  return std::clamp(sum / 32, -96, 96);
}

bool neural_requests_food(const NeuralWeights& weights, int shortage, int low_fraction,
                          int distance, bool siege, int minutes, int size) noexcept {
  // Ample supplies need no convoy. A company near starvation always gets
  // help. Between these bounds the policy can call for food proactively.
  if (low_fraction >= 22) return true;
  if (shortage < 12) return false;
  std::array<int, 8> features{shortage, low_fraction, distance / 100, siege ? 64 : 0, size};
  features[5 + game_phase(minutes)] = 64;
  // Zero extension gives old checkpoints a sensible starting threshold.
  int sum = (weights[kSupplyOffset] - 30) * 64 + 48 * shortage + 32 * low_fraction;
  for (std::size_t i = 0; i < features.size(); ++i)
    sum += std::clamp(features[i], 0, 64) * weights[kSupplyOffset + 1 + i];
  return sum > 0;
}

std::int32_t neural_objective(const NeuralWeights& weights, const NeuralInputs& inputs) noexcept {
  return neural_map_outputs(weights, inputs).back();
}

ReforgedAiParams neural_policy(const NeuralWeights& weights, const NeuralInputs& inputs) noexcept {
  std::size_t index = 0;
  std::array<std::int32_t, kNeuralHidden> hidden{};
  std::array<std::int32_t, kNeuralOutputs> output{};
  neural_layer(weights, index, std::span{inputs}.first<kNeuralBaseInputs>(), hidden);
  neural_layer(weights, index, hidden, output);
  const auto spatial = neural_map_outputs(weights, inputs);
  for (std::size_t i = 0; i < output.size(); ++i) {
    output[i] = std::clamp(output[i] + spatial[i], -64, 64);
  }
  auto policy = reforged_params(2);
  policy.attack_army_size = std::clamp(50 + output[0] / 2, 18, 50);
  policy.attack_strength_percent = std::clamp(72 + output[1], 50, 135);
  policy.gold_reserve = std::clamp(400 + 15 * output[2], 75, 1400);
  policy.defend_radius = 1250 + 10 * output[3];
  policy.upgrade_weight = std::clamp(25 + output[4] / 2, 5, 60);
  policy.max_queued_trains = std::clamp(6 + output[5] / 15, 3, 10);
  policy.village_scout_limit = std::clamp(3 + output[6] / 12, 1, 8);
  return policy;
}

namespace {
constexpr std::int16_t kEmbeddedWeights[]{
#include "neural_weights.inc"
};
static_assert(std::size(kEmbeddedWeights) == kNeuralBaseWeights ||
              std::size(kEmbeddedWeights) == kNeuralBaseWeights - kNeuralHidden - 1 ||
              std::size(kEmbeddedWeights) == kNeuralMapWeights ||
              std::size(kEmbeddedWeights) == kNeuralActionWeights ||
              std::size(kEmbeddedWeights) == kMarchWeights ||
              std::size(kEmbeddedWeights) == kPhaseOffset ||
              std::size(kEmbeddedWeights) == std::tuple_size_v<NeuralWeights>);
const NeuralWeights kTrainedNeuralWeights = [] {
  NeuralWeights weights{};
  std::ranges::copy(kEmbeddedWeights, weights.begin());
  if (std::size(kEmbeddedWeights) < kNeuralMapWeights) initialize_neural_map_weights(weights);
  if (std::size(kEmbeddedWeights) < kNeuralActionWeights) initialize_neural_action_weights(weights);
  return weights;
}();
}

ReforgedAi::ReforgedAi(GameSession& session)
    : session_(&session), command_bar_(std::make_unique<CommandBar>(session)) {}

ReforgedAi::~ReforgedAi() = default;

std::size_t ReforgedAi::start() const noexcept {
  std::size_t count = 0;
  for (PlayerId player = 0; player < kPlayerCount; ++player) {
    if (eligible_computer(session_->world(), player)) ++count;
  }
  return count;
}

void ReforgedAi::set_params(PlayerId player, const ReforgedAiParams& params) noexcept {
  if (player >= kPlayerCount) return;
  ReforgedAiParams safe = params;
  safe.tick_interval = bounded(safe.tick_interval, 1000, 120000);
  safe.attack_army_size = bounded(safe.attack_army_size, 1, 200);
  safe.attack_strength_percent = bounded(safe.attack_strength_percent, 50, 400);
  safe.retreat_strength_percent = bounded(safe.retreat_strength_percent, 10, 200);
  safe.defend_radius = bounded(safe.defend_radius, 100, 5000);
  safe.gold_reserve = bounded(safe.gold_reserve, 0, 1000000);
  safe.train_weight = bounded(safe.train_weight, 0, 1000);
  safe.upgrade_weight = bounded(safe.upgrade_weight, 0, 1000);
  safe.max_queued_trains = bounded(safe.max_queued_trains, 0, 32);
  overrides_[player] = safe;
  has_override_[player] = true;
}

ReforgedAiParams ReforgedAi::params(PlayerId player) const noexcept {
  if (player >= kPlayerCount) return reforged_params(1);
  if (has_override_[player]) return overrides_[player];
  const auto& setup = session_->world().players().setup(player);
  return reforged_params(is_neural_ai_profile(setup.ai_script) ? 2 : setup.difficulty);
}

const NeuralWeights* ReforgedAi::tactics_for(PlayerId player) const noexcept {
  if (has_override_[player] ||
      !is_neural_ai_profile(session_->world().players().setup(player).ai_script)) return nullptr;
  const auto& weights = neural_overrides_[player] ? *neural_overrides_[player] : kTrainedNeuralWeights;
  const auto output = std::span(weights).first<kNeuralActionWeights>().last<kNeuralMapHidden2 + 1>();
  return std::ranges::any_of(output, [](auto weight) { return weight != 0; }) ? &weights : nullptr;
}

void ReforgedAi::set_neural_weights(PlayerId player, const NeuralWeights& weights) {
  if (player < kPlayerCount) neural_overrides_[player] = std::make_unique<NeuralWeights>(weights);
}

ReforgedAiStats ReforgedAi::stats(PlayerId player) const noexcept {
  return player < kPlayerCount ? stats_[player] : ReforgedAiStats{};
}

ReforgedArmyTask ReforgedAi::army_task(ObjectId unit) const noexcept {
  if (session_ == nullptr) return ReforgedArmyTask::none;
  auto* environment = env_of(session_->world());
  if (environment == nullptr) return ReforgedArmyTask::none;
  const auto task = environment->env().read_int(EnvScope::for_building(unit), kArmyTask);
  if (task < static_cast<std::int32_t>(ReforgedArmyTask::train) ||
      task > static_cast<std::int32_t>(ReforgedArmyTask::return_to_base)) {
    return ReforgedArmyTask::none;
  }
  return static_cast<ReforgedArmyTask>(task);
}

void ReforgedAi::set_planning_executor(PlanningExecutor executor) {
  planning_executor_ = std::move(executor);
}

void ReforgedAi::tick(GameTime now, std::int32_t elapsed) {
  World& world = session_->world();
  const GameTime previous = std::max<GameTime>(0, now - std::max(0, elapsed));
  std::vector<PlayerId> due;
  std::array<bool, kPlayerCount> active{};
  std::array<ReforgedAiParams, kPlayerCount> policies{};
  std::array<NeuralInputs, kPlayerCount> neural_inputs{};
  std::array<StrategicView, kPlayerCount> views{};
  bool neural_active = false;
  for (PlayerId player = 0; player < kPlayerCount; ++player) {
    if (!eligible_computer(world, player)) continue;
    active[player] = true;
    const auto policy = params(player);
    policies[player] = policy;
    neural_active |= is_neural_ai_profile(world.players().setup(player).ai_script);
    const GameTime interval = std::max(1, policy.tick_interval);
    const GameTime spacing = std::max<GameTime>(1, interval / kPlayerCount);
    const GameTime offset = spacing * player;
    if ((now + offset) / interval != (previous + offset) / interval) due.push_back(player);
  }
  const auto production = [&] {
    for (const auto player : due) {
      ++stats_[player].decisions;
      produce(player, policies[player], neural_inputs[player], views[player]);
    }
  };

  constexpr GameTime contact_interval = 500;
  auto* commands = command_system(world);
  auto* heroes = hero_system_of(world);
  const auto* combat = combat_system_of(world);
  const bool check_contacts = now / contact_interval != previous / contact_interval;
  if (check_contacts && commands != nullptr && heroes != nullptr) {
    service_naval_boarding(world, *commands, *heroes);
  }
  if ((check_contacts || !due.empty()) && commands != nullptr &&
      heroes != nullptr && combat != nullptr && std::ranges::any_of(active, [](bool ai) { return ai; })) {
    std::vector<FieldFighter> fighters;
    std::vector<TerritorySnapshot> territory;
    auto* economy = economy_of(world);
    if ((!due.empty() || neural_active) && economy != nullptr) {
      for (const auto& set : economy->settlements().all()) {
        const auto* anchor = world.find(set.anchor);
        if (set.owner < kNeutralWildlife && anchor != nullptr && anchor->state.health > 0 &&
            !anchor->state.flags.unspawned) {
          territory.push_back({anchor->state.position, set.owner, set.is_stronghold()});
        }
      }
    }
    Hostilities enemies{};
    const auto* graph = world.class_graph();
    const auto military = graph == nullptr ? kNoClass : graph->lookup("Military");
    for (PlayerId player = 0; player < kNeutralWildlife; ++player) {
      for (PlayerId enemy = 0; active[player] && enemy < kNeutralWildlife; ++enemy) {
        enemies[player][enemy] = world.players().is_enemy(player, enemy);
      }
    }
    for (const auto& unit : world.objects()) {
      const auto& state = unit.state;
      if (!state.flags.is_unit || state.health <= 0 || state.flags.unspawned ||
          state.flags.commands_disabled || state.owner >= kNeutralWildlife) continue;
      const bool outside = !state.is_held() && !state.flags.hidden && !state.flags.in_air;
      if (!outside && due.empty() && !neural_active) continue;
      if (military != kNoClass && !state.flags.is_hero && !world.class_is_a(unit.id, military)) continue;
      const auto* fighter = combat->find(unit.id);
      if (fighter == nullptr || !fighter->alive || combat->attack_of(*fighter) <= 0 ||
          combat->profile(unit.class_index).water_unit) continue;
      if (held_by_carrier(world, unit.id)) continue;
      const auto area = outside ? land_area(world, state.position) : kNoLsa;
      const bool on_land = outside && (area != kNoLsa || world.lsa().size() == 0);
      ObjectId leader = kNoObject;
      if (check_contacts && on_land && active[state.owner] && !state.flags.no_ai) {
        leader = state.flags.is_hero ? unit.id : heroes->hero_of(unit.id);
        const auto* commander = world.state(leader);
        if (commander == nullptr || commander->is_held() || commander->health <= 0 ||
            distance_squared(state.position, commander->position) > 1500LL * 1500) leader = kNoObject;
      }
      fighters.push_back({state.position, unit.id, leader, state.owner, area, unit.sight,
                          (due.empty() && !check_contacts) || state.flags.no_ai
                              ? 0 : strength(*combat, *fighter), on_land});
    }

    if (neural_active) {
      for (PlayerId player = 0; player < kNeutralWildlife; ++player) {
        if (!active[player] || has_override_[player] ||
            !is_neural_ai_profile(world.players().setup(player).ai_script)) continue;
        std::int64_t gold = 0, food = 0;
        int cities = 0, soldiers = 0, field = 0, hostile_field = 0, allies = 0;
        for (const auto& unit : fighters) {
          if (unit.owner == player) {
            ++soldiers;
            field += unit.outside;
          } else if (unit.outside && enemies[player][unit.owner]) {
            ++hostile_field;
          }
        }
        if (economy != nullptr) {
          for (const auto& town : economy->settlements().all()) {
            if (town.owner != player || !town.is_stronghold()) continue;
            ++cities;
            gold += town.gold();
            food += town.food();
          }
        }
        for (PlayerId other = 0; other < kNeutralWildlife; ++other) {
          if (other != player && world.players().setup(other).control != PlayerControl::disabled &&
              world.players().are_allied(player, other)) ++allies;
        }
        const auto feature = [](std::int64_t n) { return static_cast<int>(std::clamp<std::int64_t>(n, -64, 64)); };
        const int hubs = std::max(1, cities);
        neural_inputs[player] = NeuralInputs{
            feature(now / 12000 - 40), feature(gold / (100 * hubs) - 25),
            feature(food / (140 * hubs) - 25), feature(cities * 14 - 14),
            feature(soldiers / hubs - 30), feature(field - soldiers / 2),
            feature(hostile_field / 2 - field), feature(allies * 32 - 32)};
        const auto& weights = neural_overrides_[player] ? *neural_overrides_[player] : kTrainedNeuralWeights;
        if (weights[kMarchWeights] && economy && std::ranges::find(due, player) != due.end()) {
          observe_strategy(views[player], world, *combat, *economy, fighters, player, now, weights,
                           neural_inputs[player], policies[player]);
        } else {
          policies[player] = neural_policy(weights, neural_inputs[player]);
        }
      }
    }
    std::vector<FieldContact> contacts;
    std::array<std::array<std::int64_t, kPlayerCount>, kPlayerCount> rival_danger{};
    const auto plan = [&] {
      if (check_contacts) contacts = find_field_contacts(fighters, enemies, active);
      for (const auto player : due) {
        rival_danger[player] = assess_rivals(player, territory, fighters, enemies);
      }
    };
    if (fighters.empty()) {
      production();
    } else if (planning_executor_) {
      planning_executor_(plan, production);
    } else {
      plan();
      production();
    }

    auto* environment = env_of(world);
    // Recall crews promptly even while the main army is fighting.
    if (check_contacts && environment != nullptr && economy != nullptr) {
      auto& env = environment->env();
      std::vector<ObjectId> siege_leaders;
      for (const auto& entry : env.entries()) {
        if (entry.scope.kind == EnvScopeKind::building && entry.key == kSiegeEngine) {
          siege_leaders.push_back(entry.scope.id);
        }
      }
      for (const auto leader : siege_leaders) {
        const auto* commander = world.find(leader);
        if (commander == nullptr) continue;
        const auto policy = params(commander->state.owner);
        (void)service_siege(world, *commands, *economy, *heroes, env, leader, false, &policy);
      }
    }
    const auto* movement = movement_system(world);
    for (const auto& contact : contacts) {
      const auto* hero = world.find(contact.hero);
      const auto* enemy = world.find(contact.enemy);
      if (hero == nullptr || enemy == nullptr || hero->state.is_held() ||
          hero->state.health <= 0 || enemy->state.health <= 0 || enemy->state.is_held() ||
          !world.players().is_enemy(hero->state.owner, enemy->state.owner) ||
          (movement != nullptr && !movement->grid().empty() &&
           !movement->grid().line_is_clear(contact.observer, enemy->state.position))) continue;
      const auto* order = active_order(*commands, hero->id);
      if (travelling(order) || (order != nullptr &&
          (order->verb == "enter" || order->verb == "retreat")) ||
          (environment != nullptr && environment->env().read_object(
               EnvScope::for_building(hero->id), kNavalShip) != kNoObject)) continue;

      const auto* commander = combat->find(hero->id);
      const auto* company = heroes->hero(hero->id);
      if (commander != nullptr) {
        std::int64_t field_strength = strength(*combat, *commander);
        std::int32_t field_units = 1;
        if (company != nullptr) {
          for (const auto member : company->army) {
            const auto* soldier = world.state(member);
            const auto* fighter = combat->find(member);
            if (soldier != nullptr && fighter != nullptr && fighter->alive && !soldier->is_held() &&
                distance_squared(hero->state.position, soldier->position) <= 1200LL * 1200) {
              ++field_units;
              field_strength += strength(*combat, *fighter);
            }
          }
        }
        const auto health = 100LL * commander->health / std::max(1, combat->max_health_of(*commander));
        const auto danger = distance_squared(hero->state.position, enemy->state.position);
        const auto retreat_ratio = std::max(110, 180 - params(hero->state.owner).retreat_strength_percent);
        const bool overwhelmed = contact.enemy_power * 100 >= field_strength * retreat_ratio;
        const bool wounded = health <= 35 && danger < 500LL * 500 &&
                             contact.enemy_power * 2 >= field_strength;
        const bool lost_battle = field_units <= 6 && company != nullptr && !company->army.empty() &&
            danger < 950LL * 950 && contact.enemy_power >= field_strength * 3;
        if (lost_battle || (overwhelmed && health <= 30 && danger < 450LL * 450)) {
          const Settlement* refuge = nullptr;
          auto closest = std::numeric_limits<std::int64_t>::max();
          if (economy != nullptr) {
            for (const auto& fort : economy->settlements().all()) {
              if (fort.owner != hero->state.owner || (!fort.is_outpost() && !fort.is_stronghold())) continue;
              const auto* anchor = world.state(fort.anchor);
              if (anchor == nullptr || anchor->health <= 0 || anchor->flags.unspawned ||
                  land_area(world, anchor->position) != land_area(world, hero->state.position)) continue;
              const auto distance = distance_squared(hero->state.position, anchor->position);
              if (distance_squared(enemy->state.position, anchor->position) < distance ||
                  distance >= closest) continue;
              closest = distance;
              refuge = &fort;
            }
          }
          if (refuge != nullptr) {
            if (environment != nullptr) {
              (void)service_siege(world, *commands, *economy, *heroes, environment->env(), hero->id,
                                  /*recall=*/true);
            }
            (void)heroes->detach_army(world, hero->id);
            Command escape;
            escape.name = kHeroEscape;
            escape.arg_kind = CommandArgKind::object;
            escape.object = refuge->anchor;
            if (commands->set_command(world, hero->id, "enter", escape) != 0) {
              ++stats_[hero->state.owner].army_orders;
              continue;
            }
          } else if (lost_battle) {
            (void)heroes->detach_army(world, hero->id);
          }
        }
        if (overwhelmed || wounded) {
          const auto position = retreat_point(world, economy, *hero, enemy->state.position);
          if (position != kHeldPosition && send_to_point(world, *commands, hero->id, "retreat", position)) {
            if (environment != nullptr && economy != nullptr) {
              (void)service_siege(world, *commands, *economy, *heroes, environment->env(), hero->id,
                                  /*recall=*/true);
            }
            if (health <= 18 && danger < 350LL * 350 && contact.enemy_power >= field_strength * 2) {
              (void)heroes->detach_army(world, hero->id);
            }
            ++stats_[hero->state.owner].army_orders;
          }
          continue;
        }
        const auto attack_score = reforged_action_score(field_units, field_strength,
            contact.enemy_power, 1, params(hero->state.owner).attack_strength_percent);
        const auto* tactics = tactics_for(hero->state.owner);
        const bool engage = tactics == nullptr ? attack_score.allowed :
            action_value(*tactics, ArmyAction::engage, {
                .advantage = strength_advantage(field_strength, contact.enemy_power),
                .soldiers = field_units * 2,
                .threats = static_cast<int>(std::min<std::int64_t>(64, contact.enemy_power / 30)),
                .distance = travel_cost(hero->state.position, enemy->state.position),
                .tower_safety = tower_clearance(economy == nullptr ? std::vector<TowerThreat>{} :
                    siege_towers(world, *combat, *economy, hero->state.owner, enemy->state.position),
                    enemy->state.position),
                .health = static_cast<int>(health / 2)}) > 0;
        if (!engage) {
          if (order != nullptr && order->name == kFieldEngagement) {
            const auto position = retreat_point(world, economy, *hero, enemy->state.position);
            if (position != kHeldPosition && send_to_point(world, *commands, hero->id, "retreat", position)) {
              ++stats_[hero->state.owner].army_orders;
            }
          }
          continue;
        }
      }
      if ((environment != nullptr &&
           environment->env().read_int(EnvScope::for_building(hero->id), kSiegeEngine) != 0) ||
          (order != nullptr && (order->verb == "engage" || order->name == kSiegeApproach))) continue;
      if (order != nullptr && order->verb == "capture" && economy != nullptr) {
        const auto* town = economy->settlements().for_object(order->object);
        if (town != nullptr && town->is_stronghold() &&
            world.players().is_enemy(hero->state.owner, town->owner)) continue;
      }
      if (order != nullptr && order->name == kFieldEngagement) {
        const auto* current = world.state(order->object);
        if (current != nullptr && current->health > 0 && !current->is_held() &&
            world.players().is_enemy(hero->state.owner, current->owner) &&
            distance_squared(hero->state.position, current->position) <= 1500LL * 1500) continue;
      }
      Command attack;
      attack.name = kFieldEngagement;
      attack.arg_kind = CommandArgKind::object;
      attack.object = enemy->id;
      if (commands->set_command(world, hero->id, "attack", attack) != 0) {
        ++stats_[hero->state.owner].army_orders;
      }
    }
    for (const auto player : due) command_army(player, policies[player], now, rival_danger[player], neural_inputs[player], views[player]);
  } else {
    production();
  }
}

namespace {

Race settlement_race(const World& world, const Settlement& town) {
  const auto* hall = world.find(town.anchor);
  const auto* graph = world.class_graph();
  return static_cast<Race>(hall != nullptr && graph != nullptr && hall->class_index != kNoClass
      ? race_from_name(graph->property(hall->class_index, "race")) : kNoRace);
}

int training_ceiling(Race race, int unlocked) {
  switch (race) {
    case Race::gaul: case Race::carthage: return std::max(12, unlocked);
    case Race::republican_rome: return std::max(8, unlocked);
    case Race::iberia: return 10;
    default: return std::max(1, unlocked);
  }
}

int choose_training_level(const NeuralWeights* model, int maximum, int personnel, int recruits,
                          const Settlement& town, const NeuralInputs& strategy,
                          int lesson_limit, bool has_teacher) {
  maximum = std::clamp(maximum, 1, 24);
  if (model == nullptr) return personnel < 5 ? 1 : std::min(maximum, personnel < 25 ? 4 : maximum);
  const int field_pressure = strategy[6];
  const int capacity = std::clamp(recruits * 2, 0, 48);
  const auto score = [&](int level) {
    const int effort = (level - 1) * 4;
    return action_value(*model, ArmyAction::training, {
        .advantage = -field_pressure, .soldiers = std::min(64, personnel),
        .threats = field_pressure, .distance = effort,
        .tower_safety = std::min(64, town.gold() / 75),
        .health = std::min(64, town.food() / 50),
        // Iberia needs a teacher and, above level four, temple research.
        // Report both prerequisites without changing the checkpoint layout.
        .readiness = lesson_limit ? (has_teacher ? 48 : -48) : capacity,
        .demand = lesson_limit ? (level > lesson_limit ? 48 : 0) : strategy[0]});
  };
  int selected = 1;
  int best = 0;
  const int deploy = score(1);
  for (int level = 2; level <= maximum; ++level) {
    const auto benefit = std::min(24, 2 * recruits + std::min(10, personnel / 3));
    const auto waiting = std::max(0, field_pressure) / 2 + level;
    const auto value = 8 * (score(level) - deploy) + benefit - waiting;
    if (value > best) {
      best = value;
      selected = level;
    }
  }
  return selected;
}

int training_research_priority(std::string_view name, Race race, int goal) {
  if (goal < 2) return 0;
  if ((race == Race::gaul && name == "Fights") ||
      (race == Race::republican_rome && name == "Gladiator Shows")) return 740;
  if (race == Race::carthage && goal >= 4) {
    if (name == "People's Assembly" || name == "Shared Strength") return 730;
    if (name == "Shared Triumph" && goal > 4) return 730;
  }
  if (race == Race::iberia) {
    if (goal > 4 && (name == "Code of Valor" || name == "Ancestral Knowledge")) return 735;
    if (name == "Tournaments" || name == "Heroes' Wisdom" || name == "Warriors' Wisdom") return 700;
  }
  return 0;
}

int recruit_starting_level(const ClassGraph& graph, ClassIndex recruit, const EnvStore& env,
                           const Settlement& town, std::string_view name, int same_class) {
  const auto scope = EnvScope::for_settlement(town.id);
  int level = 1;
  if (race_from_name(graph.property(recruit, "race")) == static_cast<int>(Race::carthage)) {
    if (env.read_string(scope, "Shared Triumph") == kResearched) {
      level = same_class >= 30 ? 12 : same_class >= 20 ? 8 : same_class >= 10 ? 4 : 1;
    } else if (env.read_string(scope, "Shared Strength") == kResearched) {
      level = same_class >= 30 ? 8 : same_class >= 10 ? 4 : 1;
    }
  }
  return std::max(level, env.read_int(scope, std::string("levels/") + std::string(name)));
}

bool in_training(const World& world, const EnvStore& env, ObjectId unit) {
  const auto* state = world.state(unit);
  const auto town = env.read_object(EnvScope::for_building(unit), kTrainingTown);
  return state != nullptr && town != kNoObject && live_owned(world, town, state->owner);
}

void service_town_training(World& world, CommandSystem& commands, const HeroSystem& heroes,
                           EnvStore& env, const Settlement& town, std::span<const ObjectId> recruits,
                           int goal, int sparring, int teaching, ClassIndex teacher_class) {
  const auto scope = EnvScope::for_building(town.anchor);
  env.write_int(scope, kTrainingGoal, goal);
  const auto drill = std::min(goal, sparring);
  const auto lesson = std::min(goal, teaching);
  env.write_int(scope, kDrillLevel, drill);
  env.write_int(scope, kTeachingLevel, lesson);
  const auto town_scope = EnvScope::for_settlement(town.id);
  if (env.read_string(town_scope, "autotrain") == "on") {
    // Take over any drills left running by a previous controller or save.
    (void)commands.set_command(world, town.anchor, "autotrain_stop", Command{});
  }

  const auto* graph = world.class_graph();
  const auto military = graph == nullptr ? kNoClass : graph->lookup("Military");
  const auto* combat = combat_system_of(world);
  const auto* movement = movement_system(world);
  const auto centre = world.resolve_position(town.anchor);
  const auto area = land_area(world, centre);
  const auto training_ground = [&](ObjectId recruit, int slot) {
    if (movement == nullptr || movement->grid().empty()) return kHeldPosition;
    // Keep the group within teaching and sparring range, with separate
    // destinations so the group can actually arrive and begin training.
    const auto radius = movement->radius_of(world, town.anchor);
    for (int heading = 0; heading < 360; heading += 45) {
      const auto rally = rotate_degrees({0, radius + 240}, heading);
      const auto offset = rotate_degrees({(slot % 5 - 2) * 54, (slot / 5 - 2) * 54}, heading);
      const Point point{centre.x + rally.x + offset.x, centre.y + rally.y + offset.y};
      if (land_area(world, point) == area && movement->grid().passable_3x3(point) &&
          movement->spot_free(world, recruit, point, movement->radius_of(world, recruit))) {
        return point;
      }
    }
    return kHeldPosition;
  };
  // Give a garrisoned company a deployment window even if a pupil
  // cannot reach a partner or new recruits keep arriving.
  const auto seconds = static_cast<std::int32_t>(world.time() / 1000);
  const auto eligible = [&](const WorldObject& unit) {
    const auto commander = heroes.hero_of(unit.id);
    if (commander != kNoObject) {
      const auto start = env.read_int(EnvScope::for_building(commander), kCompanyDrillStart);
      const auto elapsed = seconds + 1 - start;
      if (start > 0 && elapsed >= 120 && elapsed < 180) return false;
    }
    const auto* leader = world.state(commander);
    return unit.state.owner == town.owner && unit.state.health > 0 && !unit.state.flags.no_ai &&
           !unit.state.flags.commands_disabled && !unit.state.flags.is_hero &&
           (commander == kNoObject || (leader != nullptr && leader->holder == town.holder.object &&
                                         idle_or_default_move(active_order(commands, commander)))) &&
           (unit.state.is_held() ? unit.state.holder == town.holder.object :
             distance_squared(unit.state.position, centre) <= 1050LL * 1050);
  };
  const auto pupil = [&](const WorldObject& unit) {
    return (military == kNoClass || world.class_is_a(unit.id, military)) &&
           heroes.inherent_level(unit.id) < std::max(drill, lesson);
  };
  int pupils = 0;
  std::vector<ObjectId> teachers;
  for (const auto id : recruits) {
    const auto* unit = world.find(id);
    if (unit == nullptr || !eligible(*unit)) continue;
    if (teacher_class != kNoClass && world.class_is_a(id, teacher_class)) {
      teachers.push_back(id);
      continue;
    }
    if (pupil(*unit)) ++pupils;
  }
  const bool spar = drill > 1 && pupils >= 2;
  const bool teach = lesson > 1 && !teachers.empty() && pupils > 0;
  const bool training = town.food() > 20 && (spar || teach);
  env.write_int(scope, kTrainingTeacher, lesson > 1 && pupils > 0 && teachers.empty() ? 1 : 0);

  // Keep a small lesson group near each teacher. Already deployed pupils
  // keep their place until they reach the selected inherent level.
  std::vector<ObjectId> students;
  if (teach) {
    teachers.resize(std::min({teachers.size(), static_cast<std::size_t>(pupils), std::size_t{12}}));
    for (bool held : {false, true}) {
      for (const auto id : recruits) {
        if (students.size() >= teachers.size()) break;
        const auto* unit = world.find(id);
        if (unit != nullptr && unit->state.is_held() == held && eligible(*unit) &&
            !world.class_is_a(id, teacher_class) && pupil(*unit)) students.push_back(id);
      }
    }
  }
  int slot = 0;
  for (const auto id : recruits) {
    const auto* unit = world.find(id);
    const auto unit_scope = EnvScope::for_building(id);
    const bool reserved = env.read_object(unit_scope, kTrainingTown) == town.anchor;
    if (training && unit != nullptr && eligible(*unit) &&
        ((teach && (std::ranges::find(teachers, id) != teachers.end() ||
                    std::ranges::find(students, id) != students.end())) ||
         (spar && slot < 25 && pupil(*unit)))) {
      const auto commander = heroes.hero_of(id);
      if (commander != kNoObject) {
        const auto leader_scope = EnvScope::for_building(commander);
        const auto start = env.read_int(leader_scope, kCompanyDrillStart);
        if (start == 0 || seconds + 1 - start >= 180) {
          env.write_int(leader_scope, kCompanyDrillStart, seconds + 1);
        }
      }
      env.write_object(unit_scope, kTrainingTown, town.anchor);
      const auto* order = active_order(commands, id);
      const auto* fighter = combat == nullptr ? nullptr : combat->find(id);
      const auto full_health = fighter == nullptr ? unit->state.health : combat->max_health_of(*fighter);
      if (unit->state.is_held()) {
        if (unit->state.health * 4 >= full_health * 3 && (order == nullptr || order->verb != "advancealone")) {
          const auto position = training_ground(id, slot);
          if (position != kHeldPosition) (void)send_to_point(world, commands, id, "advancealone", position);
        }
      } else if (unit->state.health * 3 < full_health) {
        (void)send_to_object(world, commands, id, "enteralone", town.anchor);
      } else if (teach && order != nullptr && order->verb == "train") {
        (void)commands.set_command(world, id, "idle", Command{});
      } else if (spar && (order == nullptr ||
                 (order->verb != "advancealone" && order->verb != "train" && order->verb != "enteralone"))) {
        (void)commands.set_command(world, id, "train", Command{});
      }
      ++slot;
    } else if (reserved) {
      (void)env.erase(unit_scope, kTrainingTown);
      if (unit != nullptr && !unit->state.is_held() && (eligible(*unit) || unit->state.flags.training)) {
        (void)send_to_object(world, commands, id, "enteralone", town.anchor);
      }
    }
  }
  if (!training || !teach) return;
  for (std::size_t i = 0; i < students.size(); ++i) {
    const auto teacher = teachers[i];
    const auto student = students[i];
    if (world.state(teacher)->is_held() || world.state(student)->is_held()) continue;
    const auto* order = active_order(commands, teacher);
    if (idle_or_default_move(order) || (order != nullptr && order->verb == "teach")) {
      // Let the installed teach command perform movement, animation, XP rolls
      // and feedback. Never restart an active lesson on the same pupil.
      (void)send_to_object(world, commands, teacher, "teach", student);
    }
  }
}

void service_fort_benefits(World& world, EconomySystem& economy, CommandSystem& commands,
                           CommandBar& bar, PlayerId player) {
  const auto* graph = world.class_graph();
  const auto* environment = env_of(world);
  if (graph == nullptr || environment == nullptr) return;
  const auto bank = graph->lookup("ROutpost");
  const auto conversion_fort = graph->lookup("COutpost");
  const auto peasant = graph->lookup("Peasant");
  const auto* trade = commands.table().find("routpost_interest");
  std::int32_t principal = 0;
  const bool can_invest = bank != kNoClass &&
                         environment->constant("ROutpostRequiredGold", principal) && principal > 0;
  for (auto& fort : economy.settlements().all()) {
    if (fort.owner != player || !fort.is_outpost()) continue;
    const auto* anchor = world.state(fort.anchor);
    if (anchor == nullptr || anchor->health <= 0 || anchor->flags.unspawned) continue;
    const Point point = anchor->position;
    const auto area = land_area(world, point);
    if (area == kNoLsa) continue;

    if (can_invest && world.class_is_a(fort.anchor, bank)) {
      // Imperivm II pays interest automatically. Some data sets also offer
      // a command to start trading.
      const bool start_trade = trade != nullptr &&
          environment->env().read_string(EnvScope::for_settlement(fort.id), "ROutpostInterest") != "yes";
      const auto required = principal + (start_trade ? trade->cost_gold : 0);
      if (required > fort.warehouse.max_gold) continue;
      if (fort.gold() < required || fort.warehouse.max_gold == principal) fort.supplied = kNoSettlement;
      if (fort.gold() >= required) {
        if (start_trade) {
          const auto actor = fort.anchor;
          (void)bar.press_ai(player, trade->name, std::span<const ObjectId>(&actor, 1), {});
        }
        continue;
      }

      const bool inbound = std::ranges::any_of(world.objects(), [&](const WorldObject& unit) {
        if (unit.state.owner != player || unit.state.health <= 0 || unit.state.cargo <= 0 ||
            unit.state.cargo_resource != static_cast<std::int32_t>(Resource::gold)) return false;
        const auto* order = active_order(commands, unit.id);
        return order != nullptr && order->verb == "unload" && order->object == fort.anchor;
      });
      if (inbound) continue;
      const Settlement* source = nullptr;
      std::int64_t best = std::numeric_limits<std::int64_t>::max();
      for (const auto& town : economy.settlements().all()) {
        if (town.owner != player || !town.is_stronghold() || town.gold() < 1500) continue;
        const auto at = world.resolve_position(town.anchor);
        const auto distance = distance_squared(point, at);
        if (distance >= best || land_area(world, at) != area) continue;
        source = &town;
        best = distance;
      }
      if (source != nullptr) {
        const auto amount = std::min({500, required - fort.gold(), source->gold() - 1250});
        const auto mule = make_mule(world, source->id, Resource::gold, amount, /*boat=*/false);
        if (mule != kNoObject) (void)send_to_object(world, commands, mule, "unload", fort.anchor);
      }
      continue;
    }

    if (conversion_fort == kNoClass || peasant == kNoClass ||
        !world.class_is_a(fort.anchor, conversion_fort) ||
        (fort.holder.max_units > 0 && fort.holder.count() >= fort.holder.max_units)) continue;
    ObjectId recruit = kNoObject;
    bool supplied = false;
    std::int64_t closest = 3500LL * 3500;
    for (const auto& unit : world.objects()) {
      if (unit.state.owner != player || unit.state.health <= 0 || unit.state.flags.unspawned ||
          unit.state.flags.no_ai || unit.state.flags.commands_disabled ||
          !unit.state.flags.is_unit || !world.class_is_a(unit.id, peasant)) continue;
      const auto* order = active_order(commands, unit.id);
      if (unit.state.holder == fort.holder.object ||
          (order != nullptr && order->verb == "enter" && order->object == fort.anchor)) {
        supplied = true;
        break;
      }
      if (unit.state.is_held()) continue;
      if (!idle_or_default_move(order) && order->verb != "move") {
        // Called peasants often leave with an order to replenish the village's
        // recipient. Divert one only if that town has population to spare.
        if (order->verb != "enter") continue;
        const auto* destination = economy.settlements().for_object(order->object);
        if (destination == nullptr || destination->owner != player ||
            destination->population < std::max(15, destination->max_population / 2)) continue;
      }
      const auto at = unit_position(world, unit);
      const auto distance = distance_squared(at, point);
      if (distance >= closest || land_area(world, at) != area) continue;
      closest = distance;
      recruit = unit.id;
    }
    if (supplied) continue;
    if (recruit != kNoObject) {
      (void)send_to_object(world, commands, recruit, "enter", fort.anchor);
      continue;
    }

    // Call civilians only to supply a nearby conversion fort with room.
    // The retail fort script turns one arriving civilian into a maceman.
    const auto& class_commands = commands.class_index(*graph);
    std::vector<std::pair<std::int64_t, ObjectId>> sources;
    for (const auto& building : world.objects()) {
      if (building.state.owner != player || !building.state.flags.is_building ||
          building.state.flags.unspawned || building.state.health <= 0) continue;
      const auto* town = economy.settlements().for_object(building.settlement);
      if (town == nullptr || town->population < std::max(15, town->max_population / 2)) continue;
      const auto at = world.resolve_position(building.id);
      const auto distance = distance_squared(at, point);
      if (distance >= 3500LL * 3500 || land_area(world, at) != area) continue;
      const auto* queue = commands.find(building.id);
      if (queue != nullptr && std::ranges::any_of(queue->entries, [](const Command& command) {
            return command.verb == "trainpeasant";
          })) {
        supplied = true;
        break;
      }
      const auto rows = class_commands.offered(building.class_index);
      if (std::ranges::any_of(rows, [&](std::uint32_t id) {
            const auto* row = commands.table().at(id);
            return row != nullptr && row->method == "trainpeasant";
          })) sources.emplace_back(distance, building.id);
    }
    if (supplied) continue;
    std::ranges::sort(sources);
    for (const auto& [distance, source] : sources) {
      const auto rows = class_commands.offered(world.find(source)->class_index);
      if (std::ranges::any_of(rows, [&](std::uint32_t id) {
            const auto* row = commands.table().at(id);
            return row != nullptr && row->method == "trainpeasant" &&
                   bar.press_ai(player, row->name, std::span<const ObjectId>(&source, 1), {}) ==
                       CommandBar::Press::issued;
          })) break;
    }
  }
}

}  // namespace

void ReforgedAi::produce(PlayerId player, const ReforgedAiParams& policy,
                        const NeuralInputs& strategic_inputs, const StrategicView& view) {
  World& world = session_->world();
  CommandSystem* commands = command_system(world);
  EconomySystem* economy = economy_of(world);
  if (commands == nullptr || economy == nullptr) return;

  economy->route_ai_supplies(world, player);
  service_fort_benefits(world, *economy, *commands, *command_bar_, player);

  std::int64_t gold = 0;
  std::int64_t food = 0;
  std::map<SettlementId, std::int32_t> population;
  for (const Settlement& settlement : economy->settlements().all()) {
    if (settlement.owner == player) {
      gold += settlement.gold();
      food += settlement.food();
      const auto reserve = std::max(10, settlement.max_population / 4);
      population[settlement.id] = std::max(0, settlement.population - reserve);
    }
  }
  std::int32_t companies = 0;
  std::int32_t personnel = 0;
  std::int32_t mages = 0;
  std::map<ClassIndex, std::int32_t> composition;
  std::map<ObjectId, std::int32_t> garrison_recruits;
  std::map<ObjectId, std::int32_t> local_garrison_recruits;
  std::array<std::int32_t, 3> roles{};
  std::map<ObjectId, std::int32_t> local_hero_capacity;
  std::vector<ObjectId> pending_hero_hires;
  const auto* heroes = hero_system_of(world);
  const auto* combat = combat_system_of(world);
  std::vector<const Settlement*> strongholds;
  for (const Settlement& settlement : economy->settlements().all()) {
    const auto* anchor = world.find(settlement.anchor);
    if (settlement.owner == player && settlement.is_stronghold() && anchor != nullptr &&
        anchor->state.health > 0 && !anchor->state.flags.unspawned) {
      strongholds.push_back(&settlement);
    }
  }
  if (combat != nullptr) {
    const auto roster = collect_army(world, *combat, player, {}, 0, false, true, true);
    personnel = static_cast<std::int32_t>(roster.units.size());
    for (const ObjectId id : roster.units) {
      const auto* unit = world.find(id);
      ++composition[unit->class_index];
      const bool support = is_mage(world, unit->class_index);
      if (support) ++mages;
      if (!unit->state.flags.is_hero) {
        ++roles[support ? 2 : combat->profile(unit->class_index).shoots ? 1 : 0];
      }
      if (unit->state.flags.is_hero) {
        ++companies;
        if (unit->state.is_held() && heroes != nullptr) {
          const auto* record = heroes->hero(id);
          if (record != nullptr) {
            local_hero_capacity[unit->state.holder] += std::max(
                0, heroes->max_army(world, id) - static_cast<std::int32_t>(record->army.size()));
          }
        }
      } else if (unit->state.is_held() && (heroes == nullptr || heroes->hero_of(id) == kNoObject)) {
        ++garrison_recruits[unit->state.holder];
        ++local_garrison_recruits[unit->state.holder];
      } else if (!unit->state.is_held() && (heroes == nullptr || heroes->hero_of(id) == kNoObject)) {
        const auto* order = active_order(*commands, id);
        const auto* fighter = combat->find(id);
        const auto* target = fighter == nullptr ? nullptr : world.find(fighter->target);
        if (!idle_or_default_move(order) || (target != nullptr && target->state.health > 0 &&
            target->state.owner < kNeutralWildlife && world.players().is_enemy(player, target->state.owner))) {
          continue;
        }
        const Point at = unit_position(world, *unit);
        const LsaId area = land_area(world, at);
        const Settlement* nearest = nullptr;
        std::int64_t nearest_distance = std::numeric_limits<std::int64_t>::max();
        for (const Settlement* settlement : strongholds) {
          const Point centre = world.resolve_position(settlement->anchor);
          const LsaId home_area = land_area(world, centre);
          const auto distance = distance_squared(at, centre);
          if (distance > 2600LL * 2600 ||
              (area != home_area && tunnel_to(world, area, home_area) == kNoObject)) continue;
          const auto routed_distance = distance + (area == home_area ? 0 : 2000LL * 2000);
          if (routed_distance >= nearest_distance) continue;
          nearest_distance = routed_distance;
          nearest = settlement;
        }
        if (nearest != nullptr) ++garrison_recruits[nearest->holder.object];
      }
    }
  }
  const auto standing_composition = composition;
  for (const auto& object : world.objects()) {
    if (object.state.owner != player || object.state.health <= 0 || object.state.flags.unspawned) continue;
    const auto* queue = commands->find(object.id);
    if (queue == nullptr) continue;
    for (const auto& order : queue->entries) {
      if (order.verb == "hirehero") {
        ++companies;
        ++personnel;
        if (const auto* town = economy->settlements().for_object(object.settlement)) {
          pending_hero_hires.push_back(town->holder.object);
        }
      } else if (const auto* row = commands->table().find(order.name)) {
        const auto recruit = recruit_class(world, *row);
        if (recruit == kNoClass) continue;
        ++personnel;
        ++composition[recruit];
        if (is_mage(world, recruit)) ++mages;
      }
    }
  }
  if (const auto* repair = commands->table().find("repair gate"); repair != nullptr) {
    for (const auto& gate : world.objects()) {
      if (!gate.state.flags.is_building || gate.state.flags.unspawned || gate.state.owner != player ||
          gate.state.damage_state != 3 || gate.object == nullptr ||
          !gate.object->is_a(NativeClass::gate)) continue;
      const auto* town = economy->settlements().for_object(gate.settlement);
      if (town == nullptr || town->owner != player || town->gold() < repair->cost_gold ||
          town->food() < repair->cost_food || commands->command_count_named(gate.id, repair->name) != 0) continue;
      const auto actor = gate.id;
      if (command_bar_->press_ai(player, repair->name, std::span<const ObjectId>(&actor, 1), {}) ==
              CommandBar::Press::issued &&
          commands->command_count_named(actor, repair->name) != 0) {
        gold -= repair->cost_gold;
        food -= repair->cost_food;
      }
    }
  }
  std::vector<ObjectId> buildings;
  for (const auto& building : world.objects()) {
    if (building.state.owner != player || !building.state.flags.is_building) continue;
    buildings.push_back(building.id);
  }
  if (const auto* graph = world.class_graph()) {
    const auto arena = graph->lookup("BaseArena");
    const auto forge = graph->lookup("BaseBlacksmith");
    std::stable_partition(buildings.begin(), buildings.end(),
                          [&](ObjectId actor) {
      return (arena != kNoClass && world.class_is_a(actor, arena)) ||
             (forge != kNoClass && world.class_is_a(actor, forge));
    });
  }
  std::map<SettlementId, std::int32_t> hero_budget;
  std::map<SettlementId, std::int32_t> equipment_budget;
  std::map<SettlementId, std::int32_t> tech_started;
  auto* environment = env_of(world);
  const auto* tactics = tactics_for(player);
  const auto player_scope = EnvScope::for_player(player_to_script(player));
  const auto unlocked = environment == nullptr ? 0 : environment->env().read_int(player_scope, "maxtrainlevel");
  std::map<SettlementId, int> training_goals;
  if (environment != nullptr && heroes != nullptr && !strongholds.empty()) {
    auto& env = environment->env();
    std::map<ObjectId, std::vector<ObjectId>> cohorts;
    for (const auto& unit : world.objects()) {
      if (unit.state.owner != player || !unit.state.flags.is_unit || unit.state.health <= 0) continue;
      const auto* home = economy->settlements().for_object(unit.state.holder);
      const auto anchor = home != nullptr && home->is_stronghold() && home->owner == player
          ? home->anchor : env.read_object(EnvScope::for_building(unit.id), kTrainingTown);
      if (anchor != kNoObject) cohorts[anchor].push_back(unit.id);
    }
    const auto* graph = world.class_graph();
    const auto teacher = graph == nullptr ? kNoClass : graph->lookup("IEnchantress");
    for (const auto* town : strongholds) {
      const auto race = settlement_race(world, *town);
      const auto& cohort = cohorts[town->anchor];
      const bool iberian = race == Race::iberia;
      const int teaching = !iberian ? 0 :
          env.read_string(player_scope, "Ancestral Knowledge") == kResearched ? 10 : 4;
      const bool has_teacher = iberian && teacher != kNoClass && std::ranges::any_of(cohort, [&](ObjectId id) {
        return world.class_is_a(id, teacher);
      });
      auto goal = choose_training_level(tactics, training_ceiling(race, unlocked), personnel,
                                        static_cast<int>(cohort.size()), *town, strategic_inputs,
                                        teaching, has_teacher);
      // Carthaginian recruitment awards experience in discrete tiers.
      if (race == Race::carthage && goal > 1) goal = ((goal + 3) / 4) * 4;
      training_goals.emplace(town->id, goal);
      service_town_training(world, *commands, *heroes, env, *town, cohort, goal,
                            iberian || race == Race::carthage ? 0 : unlocked, teaching,
                            teaching > 0 ? teacher : kNoClass);
    }
  }
  const auto training_priority = [&](std::string_view name, Race race, int goal) {
    const auto* upgrade = environment == nullptr ? nullptr : environment->research().find(name);
    if (upgrade == nullptr) return 0;
    const auto ranks = std::ranges::any_of(upgrade->assigns, [](const ResearchAssignment& effect) {
      return effect.key == "maxtrainlevel";
    });
    if (ranks) return race != Race::iberia && goal > std::max(1, unlocked) ? 750 : 0;
    return training_research_priority(name, race, goal);
  };
  const auto priorities = environment != nullptr && policy.upgrade_weight > 0
      ? military_research_priorities(world, environment->research()) : std::map<std::string_view, int>{};
  std::map<ClassIndex, int> equipment_tier;
  if (const auto* graph = world.class_graph(); graph != nullptr && environment != nullptr) {
    for (const auto& research : environment->research().all()) {
      const auto rank = priorities.find(research.name);
      const auto trained = graph->lookup(research.records);
      if (rank == priorities.end() || rank->second < kEliteResearch ||
          !inherits(*graph, trained, "Military")) continue;
      equipment_tier[trained] = std::max(equipment_tier[trained], rank->second);
    }
  }
  const auto tech_priority = [&](std::string_view name) {
    const auto found = priorities.find(name);
    if (found == priorities.end()) return 0;
    const int priority = found->second;
    return personnel < 18 && priority >= kEliteResearch ? 640 : priority;
  };
  Selection& selection = session_->selections().player(player);
  const std::vector<ObjectId> previous(selection.ids().begin(), selection.ids().end());

  struct ProductionMenu {
    ObjectId actor;
    std::vector<CommandButton> buttons;
  };
  struct ResearchGoal {
    ObjectId actor = kNoObject;
    std::string name;
    int priority = 0;
    int cost = 0;
  };
  std::vector<ProductionMenu> menus;
  std::map<SettlementId, ResearchGoal> goals;
  std::map<SettlementId, ResearchGoal> training_projects;
  std::map<SettlementId, ClassIndex> equipped_elites;
  const auto unreserved_gold = [&] { return std::max<std::int64_t>(0, gold - policy.gold_reserve); };
  const auto assembly_size = std::clamp(policy.attack_army_size / 2, 10, 25);
  const auto company_size = std::clamp(policy.attack_army_size, 20, 50);
  const auto recruits_needed = [&](ObjectId holder) {
    return assembly_size + 4 + local_hero_capacity[holder];
  };
  const auto has_local_surplus = [&](const Settlement& town) {
    return local_garrison_recruits[town.holder.object] >= recruits_needed(town.holder.object);
  };
  const auto can_hire_commander = [&](const Settlement* town) {
    if (companies == 0) return true;
    if (town == nullptr || companies >= kCompanyLimit ||
        std::ranges::find(pending_hero_hires, town->holder.object) != pending_hero_hires.end()) return false;
    return has_local_surplus(*town) ||
           (personnel >= companies * company_size + assembly_size &&
            garrison_recruits[town->holder.object] >= recruits_needed(town->holder.object));
  };
  for (const ObjectId actor : buildings) {
    const auto* building = world.find(actor);
    if (building == nullptr || building->internal != InternalKind::none || !building->state.flags.is_building ||
        building->state.flags.unspawned || building->state.health <= 0 ||
        building->state.owner != player) continue;
    session_->selections().assign(player, std::span<const ObjectId>(&actor, 1));
    menus.push_back({actor, command_bar_->describe(player)});
    const auto* town = economy->settlements().for_object(building->settlement);
    if (town != nullptr && town->is_stronghold() && can_hire_commander(town)) {
      for (const auto& button : menus.back().buttons) {
        const auto* row = commands->table().find(button.name);
        if (row == nullptr || row->method != "hirehero" || button.cost_gold > town->warehouse.max_gold) continue;
        auto& budget = hero_budget[town->id];
        if (budget == 0 || button.cost_gold < budget) budget = button.cost_gold;
      }
    }
    if (town != nullptr && environment != nullptr && personnel >= 8 && training_goals.contains(town->id)) {
      const auto race = settlement_race(world, *town);
      for (const auto& button : menus.back().buttons) {
        const auto priority = training_priority(button.name, race, training_goals.at(town->id));
        if (priority == 0 || button.cost_gold > town->warehouse.max_gold ||
            !environment->can_research(*town, button.name) ||
            commands->command_count_named(actor, button.name) != 0) continue;
        auto& project = training_projects[town->id];
        if (priority > project.priority) project = {actor, button.name, priority, button.cost_gold};
      }
    }
    if (town == nullptr || personnel < 18 || personnel >= kMilitaryLimit) continue;
    for (const auto& button : menus.back().buttons) {
      if (!button.enabled || button.needs_target || button.cost_gold > town->warehouse.max_gold ||
          commands->command_count_named(actor, button.name) != 0) continue;
      const auto* row = commands->table().find(button.name);
      const auto trained = row == nullptr ? kNoClass : recruit_class(world, *row);
      if (equipment_tier.contains(trained) &&
          environment->env().read_string(EnvScope::for_settlement(town->id), recruit_key(*row)) == kResearched) {
        const auto current = equipped_elites.find(town->id);
        if (current == equipped_elites.end() || equipment_tier.at(trained) > equipment_tier.at(current->second)) {
          equipped_elites[town->id] = trained;
        }
      }
      const auto priority = tech_priority(button.name);
      if (priority < kEliteResearch) continue;
      auto& goal = goals[town->id];
      if (priority <= goal.priority) continue;
      goal = {actor, button.name, priority, button.cost_gold};
    }
  }
  for (const auto& [id, goal] : goals) {
    const auto* town = economy->settlements().find(id);
    equipment_budget[id] = std::min(town->warehouse.max_gold, goal.cost + policy.gold_reserve);
  }
  const auto upgrade_reserve = [&](SettlementId id) {
    const auto training = training_projects.find(id);
    return training != training_projects.end() ? training->second.cost + policy.gold_reserve
                                               : equipment_budget[id];
  };
  std::stable_partition(menus.begin(), menus.end(), [&](const ProductionMenu& menu) {
    const auto* building = world.find(menu.actor);
    const auto* town = economy->settlements().for_object(building->settlement);
    return town != nullptr && ((training_projects.contains(town->id) &&
           training_projects.at(town->id).actor == menu.actor) ||
           (goals.contains(town->id) && goals.at(town->id).actor == menu.actor));
  });

  for (const auto& menu : menus) {
    const auto actor = menu.actor;
    const auto* building = world.find(actor);
    ++stats_[player].buildings;
    const auto* settlement = economy->settlements().for_object(building->settlement);
    const auto planned = settlement == nullptr ? training_goals.end() : training_goals.find(settlement->id);
    const auto training_goal = planned == training_goals.end() ? 1 : planned->second;
    const auto race = settlement == nullptr ? static_cast<Race>(kNoRace) : settlement_race(world, *settlement);
    const auto goal = settlement == nullptr ? goals.end() : goals.find(settlement->id);
    const auto preferred = settlement == nullptr ? equipped_elites.end() : equipped_elites.find(settlement->id);
    const bool recruiting_elites = preferred != equipped_elites.end() &&
        (goal == goals.end() || goal->second.priority <= equipment_tier.at(preferred->second)) &&
        composition[preferred->second] < std::clamp(personnel / 5, 3, 20);
    session_->selections().assign(player, std::span<const ObjectId>(&actor, 1));
    const auto& buttons = menu.buttons;
    std::int32_t queued_trains = 0;
    for (const CommandDef& row : commands->table().commands()) {
      if (row.train_command) {
        queued_trains += static_cast<std::int32_t>(commands->command_count_named(actor, row.name));
      }
    }
    const CommandButton* chosen = nullptr;
    std::int64_t chosen_score = std::numeric_limits<std::int64_t>::min();
    for (const CommandButton& button : buttons) {
      if (!button.enabled || button.needs_target) continue;
      const CommandDef* def = commands->table().find(button.name);
      if (def == nullptr) continue;
      if (def->method == "military_training" || (!def->train_command && !def->research_command)) continue;
      const bool hero = def->method == "hirehero";
      const auto recruit = recruit_class(world, *def);
      const bool recruits = recruit != kNoClass;
      const bool mage = recruits && is_mage(world, recruit);
      const bool needed_teacher = mage && settlement != nullptr && environment != nullptr &&
          recruit_key(*def) == "IEnchantress" && environment->env().read_int(
              EnvScope::for_building(settlement->anchor), kTrainingTeacher) != 0;
      const auto mage_limit = std::max(1, companies * 2);
      if (mage && !needed_teacher && (mages >= mage_limit || personnel < 8)) continue;
      if (needed_teacher && commands->command_count_named(actor, button.name) != 0) continue;
      if (hero && !can_hire_commander(settlement)) continue;
      const auto reserve_commander_slot = !hero && companies == 0 ? 1 : 0;
      if ((hero || recruits) && personnel >= kMilitaryLimit - reserve_commander_slot) continue;
      if (def->train_command && !recruits && !hero) continue;
      if (def->train_command) ++stats_[player].train_rows;
      if (def->train_command && queued_trains >= policy.max_queued_trains) continue;
      if (hero && settlement != nullptr) hero_budget[settlement->id] = button.cost_gold;

      const auto training_tech = def->research_command ? training_priority(button.name, race, training_goal) : 0;
      if (training_tech == 0 && def->research_command && environment != nullptr) {
        const auto* upgrade = environment->research().find(button.name);
        if (upgrade != nullptr && std::ranges::any_of(upgrade->assigns, [](const ResearchAssignment& effect) {
              return effect.key == "maxtrainlevel";
            })) continue;
      }
      const auto tech = std::max(tech_priority(button.name), training_tech);
      const bool pursuing_goal = goal != goals.end() && actor == goal->second.actor &&
                                 button.name == goal->second.name;
      const bool preferred_recruit = recruiting_elites && recruit == preferred->second;
      if (def->research_command &&
          (commands->command_count_named(actor, button.name) != 0 ||
           (training_tech == 0 && (recruiting_elites || (goal != goals.end() && !pursuing_goal))))) continue;
      // Use the reserve when the player needs a first commander or has a
      // garrison with enough surplus recruits to form another company.
      const bool must_command = hero &&
          (companies == 0 || (settlement != nullptr && has_local_surplus(*settlement)));
      const auto spendable_gold = must_command || needed_teacher || training_tech > 0 ? gold : unreserved_gold();
      if (button.cost_gold > spendable_gold || button.cost_food > food) continue;
      const auto treasury_reserve = settlement == nullptr || hero ? 0 :
          hero_budget[settlement->id] + (needed_teacher || training_tech > 0 ||
          (!training_projects.contains(settlement->id) && (pursuing_goal || preferred_recruit))
              ? 0 : upgrade_reserve(settlement->id));
      // Leave enough for a batch of recruits after buying an improvement.
      const auto recruitment_fund = def->research_command && personnel >= 18 && tech < 680 ? 650 : 0;
      if (def->research_command && settlement != nullptr && tech_started[settlement->id] != 0) continue;
      if (settlement != nullptr &&
          (button.cost_gold > settlement->gold() - treasury_reserve - recruitment_fund ||
           button.cost_food > settlement->food())) continue;
      if (button.cost_pop > 0 && (settlement == nullptr || button.cost_pop > population[settlement->id])) continue;
      std::int64_t score = (hero ? 2000 : needed_teacher ? 900 : training_tech > 0 ? 500 : 0) + tech +
          (def->train_command ? policy.train_weight : policy.upgrade_weight) - button.priority;
      if (recruits && !hero && combat != nullptr) {
        const auto profile = combat->profile(recruit);
        const auto* graph = world.class_graph();
        const bool equipped = graph != nullptr && settlement != nullptr && environment != nullptr &&
            environment->env().read_string(EnvScope::for_settlement(settlement->id),
                                            recruit_key(*def)) == kResearched;
        const auto role = mage ? ArmyAction::support : profile.shoots ? ArmyAction::ranged : ArmyAction::infantry;
        const auto count = standing_composition.find(recruit);
        const int same_class = count == standing_composition.end() ? 0 : count->second;
        const int starting_level = graph != nullptr && settlement != nullptr && environment != nullptr ?
            recruit_starting_level(*graph, recruit, environment->env(), *settlement,
                                   recruit_key(*def), same_class) : 1;
        if (tactics != nullptr) {
          const auto role_index = mage ? 2 : profile.shoots ? 1 : 0;
          score += 20 * view.output[7 + role_index];
          const auto desired = mage ? std::max(1, companies * 2) :
                               profile.shoots ? std::max(5, personnel / 3) : std::max(10, personnel * 2 / 3);
          score += 20 * action_value(*tactics, role, {
              .advantage = std::clamp(profile.damage - 20, -64, 64),
              .soldiers = std::min(64, same_class * 2),
              .threats = strategic_inputs[6],
              .distance = std::min(64, button.cost_gold / 8),
              .tower_safety = std::min(64, profile.armor_slash + profile.armor_pierce),
              .health = std::min(64, profile.max_health / 12),
              .readiness = std::clamp(4 * (starting_level - training_goal), -64, 64),
              .demand = std::clamp((desired - roles[role_index]) * 3, -64, 64)});
        }
        if (race == Race::carthage && training_goal >= 4 && !mage) {
          score += 140 * (std::min(starting_level, training_goal) - 1) + 8 * std::min(30, same_class);
        }
        score += mage ? 350 : (preferred_recruit ? 400 : equipped ? 200 : 0) + 3 * profile.damage + profile.max_health / 5 +
                             2 * (profile.armor_slash + profile.armor_pierce) +
                             (profile.shoots ? 28 : 0) - 3 * composition[recruit];
      }
      if (score > chosen_score) {
        chosen = &button;
        chosen_score = score;
      }
    }
    if (chosen != nullptr) {
      const CommandDef* def = commands->table().find(chosen->name);
      const auto recruit = recruit_class(world, *def);
      const bool mage = recruit != kNoClass && is_mage(world, recruit);
      const std::size_t queued_before = commands->command_count_named(actor, chosen->name);
      const bool research_before = def != nullptr && def->research_command &&
                                   commands->player_holds_row(world, player, *def);
      if (def->train_command) ++stats_[player].train_attempts;
      CommandBar::Flags flags;
      if (recruit != kNoClass && def->method != "hirehero" && settlement != nullptr) {
        auto quantity = std::min(policy.max_queued_trains - queued_trains,
                                 kMilitaryLimit - personnel - (companies == 0 ? 1 : 0));
        if (chosen->cost_gold > 0) quantity = static_cast<std::int32_t>(std::min<std::int64_t>(
            quantity, std::min<std::int64_t>(settlement->gold() - hero_budget[settlement->id] -
                                             (!training_projects.contains(settlement->id) &&
                                              recruiting_elites && recruit == preferred->second
                                                  ? 0 : upgrade_reserve(settlement->id)),
                          unreserved_gold()) /
                          chosen->cost_gold));
        if (chosen->cost_food > 0) quantity = std::min(quantity, settlement->food() / chosen->cost_food);
        if (chosen->cost_pop > 0) quantity = std::min(quantity, population[settlement->id] / chosen->cost_pop);
        if (mage) quantity = std::min(quantity, std::max(1, std::max(1, companies * 2) - mages));
        if (mage && recruit_key(*def) == "IEnchantress" && environment != nullptr &&
            environment->env().read_int(EnvScope::for_building(settlement->anchor), kTrainingTeacher) != 0) {
          quantity = std::min(quantity, 1);
        }
        flags.repeat = static_cast<std::uint8_t>(std::max(1, quantity));
      }
      const CommandBar::Press result = command_bar_->press_ai(
          player, chosen->name, std::span<const ObjectId>(&actor, 1), flags);
      const auto queued_after = commands->command_count_named(actor, chosen->name);
      const auto queued = queued_after > queued_before ? queued_after - queued_before : 0;
      const bool research_started = def != nullptr && def->research_command && !research_before &&
                                    commands->player_holds_row(world, player, *def);
      if (result == CommandBar::Press::issued && def != nullptr && (queued || research_started)) {
        const auto paid = static_cast<std::int32_t>(std::max<std::size_t>(1, queued));
        gold -= static_cast<std::int64_t>(chosen->cost_gold) * paid;
        food -= static_cast<std::int64_t>(chosen->cost_food) * paid;
        if (settlement != nullptr) population[settlement->id] -= chosen->cost_pop * paid;
        if (def->method == "hirehero") {
          ++companies;
          if (settlement != nullptr) {
            pending_hero_hires.push_back(settlement->holder.object);
            hero_budget[settlement->id] = 0;
          }
        }
        if (def->train_command) {
          if (def->method == "hirehero" || recruit != kNoClass) {
            personnel += static_cast<std::int32_t>(queued);
          }
          if (recruit != kNoClass) composition[recruit] += static_cast<std::int32_t>(queued);
          if (mage) mages += static_cast<std::int32_t>(queued);
          stats_[player].train_queued += queued;
        } else {
          if (settlement != nullptr) {
            tech_started[settlement->id] = tech_priority(chosen->name);
            if (goal != goals.end() && chosen->name == goal->second.name) equipment_budget[settlement->id] = 0;
          }
          ++stats_[player].upgrades_queued;
        }
      }
    }
    session_->selections().assign(player, std::span<const ObjectId>(&actor, 0));
  }
  session_->selections().assign(player, previous);
}

namespace {
// Return true only when the march itself must pause. A mule follows a
// moving army or a siege without replacing the hero's orders.
bool company_supply(World& world, EconomySystem& economy, CommandSystem& commands,
                    HeroSystem& heroes, FeederSystem& feeder, EnvStore& env,
                    const NeuralWeights& weights, ObjectId hero, GameTime now) {
  const auto* leader = world.find(hero);
  const auto* company = heroes.hero(hero);
  if (!leader || !company || company->army.empty() || leader->state.is_held() ||
      leader->state.health <= 0 || leader->state.flags.in_air) return false;
  const auto scope = EnvScope::for_building(hero);
  if (env.read_object(scope, kNavalShip) != kNoObject) return false;
  const auto* order = active_order(commands, hero);
  if (order && (order->verb == "retreat" || order->verb == "enter" ||
                order->verb == "teleport")) return false;
  const auto player = leader->state.owner;
  const auto at = leader->state.position;
  const auto area = land_area(world, at);
  if (area == kNoLsa && world.lsa().size()) return false;
  int need = 0, capacity = 0, consumers = 0, low = 0;
  const auto count = [&](ObjectId id) {
    const auto* ration = feeder.find(id);
    if (!ration || !ration->feeds || ration->max_food <= 0 || !live_owned(world, id, player)) return;
    ++consumers;
    low += ration->food * 4 <= ration->max_food;
    capacity += ration->max_food;
    need += std::max(0, ration->max_food - ration->food);
  };
  count(hero);
  for (const auto id : company->army) count(id);
  if (!capacity || need * 64 < capacity * 12) return false;

  constexpr std::string_view wagon_key = "Reforged supply wagon";
  constexpr std::string_view sent_key = "Reforged supply departure";
  const auto wagon = env.read_object(scope, wagon_key);
  const auto* carrier = world.state(wagon);
  if (carrier && carrier->owner == player && carrier->health > 0 && carrier->cargo > 0 &&
      carrier->cargo_resource == static_cast<int>(Resource::food)) {
    const auto* job = active_order(commands, wagon);
    if (job && job->verb == "follow" && job->object == hero) return false;
    if (idle_or_default_move(job) &&
        send_to_object(world, commands, wagon, "follow", hero)) return false;
  }
  const bool siege = env.read_int(scope, kSiegeEngine) || (order && order->name == kSiegeApproach);
  const Settlement* source = nullptr;
  std::int64_t nearest = std::numeric_limits<std::int64_t>::max();
  for (const auto& town : economy.settlements().all()) {
    if (town.owner != player || (!town.is_village() && !town.is_stronghold()) ||
        !live_owned(world, town.anchor, player) || town.food() < 20) continue;
    const auto point = world.resolve_position(town.anchor);
    const auto distance = distance_squared(at, point);
    if (distance < nearest && land_area(world, point) == area) {
      source = &town;
      nearest = distance;
    }
  }
  if (!source || !neural_requests_food(weights, 64 * need / capacity, 64 * low / consumers,
          static_cast<int>(isqrt(nearest)), siege, static_cast<int>(now / 60000), consumers)) return false;

  // Keep a minimum for the source. The carrier's own max_load also applies.
  const int surplus = source->food() - (source->is_village() ? 40 : 100);
  const auto sent = env.read_int(scope, sent_key);
  if (nearest > 450LL * 450 && surplus >= 20 && (!sent || now - sent >= 60000)) {
    const auto source_id = source->id;
    const auto anchor = source->anchor;
    const auto mule = make_mule(world, source_id, Resource::food, std::min(need, surplus), false);
    if (mule != kNoObject) {
      env.write_int(scope, sent_key, static_cast<int>(now));
      if (commands.binds(world, mule, "follow", CommandArgKind::object) &&
          send_to_object(world, commands, mule, "follow", hero)) {
        env.write_object(scope, wagon_key, mule);
        return false;
      }
      (void)send_to_object(world, commands, mule, "unload", anchor);
    }
    source = economy.find(source_id);
    if (!source) return false;
  }
  // Do not pull crews off their engine or cancel combat to visit a depot.
  order = active_order(commands, hero);
  if (siege || (order && (order->verb == "attack" || order->verb == "engage" ||
                          order->verb == "capture"))) return false;
  if (source->is_stronghold())
    return send_to_object(world, commands, hero, "enter", source->anchor);
  // Villages feed nearby units in the field. They cannot garrison a company.
  const auto where = world.resolve_position(source->anchor);
  if (nearest <= 200LL * 200) return false;
  if (order && order->name == "Reforged resupply" && order->object == source->anchor) return true;
  return send_to_point(world, commands, hero, "move", where, source->anchor, "Reforged resupply");
}
}  // namespace

void ReforgedAi::command_army(PlayerId player, const ReforgedAiParams& policy, GameTime now,
                            const std::array<std::int64_t, kPlayerCount>& rival_danger,
                            const NeuralInputs& strategic_inputs, const StrategicView& view) {
  World& world = session_->world();
  CombatSystem* combat = combat_system_of(world);
  EconomySystem* economy = economy_of(world);
  CommandSystem* commands = command_system(world);
  HeroSystem* heroes = hero_system_of(world);
  if (combat == nullptr || economy == nullptr || commands == nullptr || heroes == nullptr) return;

  const Army army = collect_army(world, *combat, player, {}, 0, false);
  stats_[player].army_units_seen += army.units.size();
  auto* environment = env_of(world);
  if (environment != nullptr) {
    auto& env = environment->env();
    for (const auto& building : world.objects()) {
      if (building.state.owner != player || !building.state.flags.is_building) continue;
      const auto* queue = commands->find(building.id);
      const bool training = queue != nullptr && std::ranges::any_of(queue->entries, [&](const Command& order) {
        const auto* def = commands->table().find(order.name);
        return def != nullptr && def->train_command;
      });
      const auto scope = EnvScope::for_building(building.id);
      const auto old_task = env.read_int(scope, kArmyTask);
      if (training) set_army_task(env, building.id, ReforgedArmyTask::train);
      else if (old_task == static_cast<std::int32_t>(ReforgedArmyTask::train)) {
        set_army_task(env, building.id, ReforgedArmyTask::none);
      }
    }
    for (const auto& unit : world.objects()) {
      if (unit.state.owner != player || !unit.state.flags.is_unit || !unit.state.is_held() ||
          unit.state.health <= 0) continue;
      const auto* town = economy->settlements().for_object(unit.state.holder);
      const auto* order = active_order(*commands, unit.id);
      set_army_task(env, unit.id, order != nullptr && order->name == kVillageScout ?
                    ReforgedArmyTask::conquer_village :
                    town != nullptr && town->is_outpost() ? ReforgedArmyTask::defend_fort :
                    town != nullptr && town->is_stronghold() ? ReforgedArmyTask::defend :
                                                               ReforgedArmyTask::hold);
    }
  }
  const PlayerTable& players = world.players();
  const auto alive_anchor = [&](const Settlement& settlement) {
    const auto* anchor = world.find(settlement.anchor);
    return anchor != nullptr && anchor->state.health > 0 && !anchor->state.flags.unspawned;
  };
  const auto hostile = [&](PlayerId owner) {
    return owner < kNeutralWildlife && players.is_enemy(player, owner);
  };
  const auto& weights = neural_overrides_[player] ? *neural_overrides_[player] : kTrainedNeuralWeights;
  const bool rank_spatially = !has_override_[player] &&
      is_neural_ai_profile(players.setup(player).ai_script) &&
      std::ranges::any_of(std::span(weights).first<kNeuralMapWeights>().last<kNeuralMapHidden2 + 1>(),
                          [](auto weight) { return weight != 0; });
  const auto* tactics = tactics_for(player);
  const bool strategic = tactics && weights[kMarchWeights];
  // A siege is one objective. The placement, crew and breach are scripted.
  const bool committed_siege = tactics != nullptr;
  struct Observer { Point at; std::int32_t sight; };
  struct ObservedTroop { Point at; PlayerId owner; };
  std::vector<Observer> observers;
  std::vector<ObservedTroop> field_troops;
  std::map<ObjectId, int> intact_gates;
  const auto* match = match_system_of(world);
  const auto* fog = fog_system_of(world);
  const auto* graph = world.class_graph();
  const auto military = graph == nullptr ? kNoClass : graph->lookup("Military");
  const bool use_fog = match != nullptr && match->rules().fog_of_war;
  if (rank_spatially || tactics != nullptr) {
    for (const auto& object : world.objects()) {
      const auto& state = object.state;
      if (object.internal != InternalKind::none || state.health <= 0 || state.flags.unspawned ||
          state.flags.hidden || state.is_held()) continue;
      if (object.sight > 0 && (state.owner == player || players.in_side_mask(player, state.owner))) {
        observers.push_back({state.position, object.sight});
      }
      if (state.flags.is_unit && !state.flags.in_air && state.owner < kNeutralWildlife &&
          (state.flags.is_hero || (military != kNoClass && world.class_is_a(object.id, military)))) {
        field_troops.push_back({state.position, state.owner});
      }
      if (object.object != nullptr && object.object->is_a(NativeClass::gate) && !breached(object)) {
        ++intact_gates[object.settlement];
      }
    }
  }
  const auto visible = [&](Point position) {
    return !use_fog || std::ranges::any_of(observers, [&](const Observer& observer) {
      return distance_squared(position, observer.at) <= 1LL * observer.sight * observer.sight;
    });
  };
  if (use_fog) {
    std::erase_if(field_troops, [&](const ObservedTroop& troop) {
      return hostile(troop.owner) && !visible(troop.at);
    });
  }

  enum class ObjectiveUse { explore, assault, resupply };
  std::map<ObjectId, NeuralInputs> observation_cache;
  const auto spatial_value = [&](const Settlement& target, Point origin, int company_size,
                                 ObjectId cave, bool sea, ObjectiveUse use) -> std::int64_t {
    if (!rank_spatially) return 0;
    const auto point = world.resolve_position(target.anchor);
    const auto scale = [](std::int64_t value) {
      return static_cast<std::int32_t>(std::clamp<std::int64_t>(value, -64, 64));
    };
    auto [entry, first_visit] = observation_cache.try_emplace(target.anchor, strategic_inputs);
    auto& cached = entry->second;
    if (first_visit) {
      const bool allied = target.owner == player || players.are_allied(player, target.owner);
      const bool in_sight = allied || visible(point);
      const bool explored = in_sight || (fog != nullptr && fog->map().explored(point, player));
      std::int64_t enemy_distance = 2500LL * 2500;
      Point enemy_offset{};
      for (const auto& troop : field_troops) {
        const auto at = troop.at;
        const auto distance = distance_squared(at, point);
        if (distance > 2500LL * 2500) continue;
        if (hostile(troop.owner)) {
          cached[25] += strategic ? 1 : 3;
          if (distance <= 950LL * 950) cached[10] += strategic ? 1 : 6;
          if (distance < enemy_distance) {
            enemy_distance = distance;
            enemy_offset = {at.x - point.x, at.y - point.y};
          }
        } else if ((troop.owner == player || players.are_allied(player, troop.owner)) &&
                   distance <= 1300LL * 1300) {
          cached[9] += strategic ? 1 : 4;
        }
      }
      std::int64_t supply_distance = 8000LL * 8000;
      for (const auto& town : economy->settlements().all()) {
        if (!alive_anchor(town) || (town.owner != player && !players.are_allied(player, town.owner))) continue;
        const auto at = world.resolve_position(town.anchor);
        const auto distance = distance_squared(at, point);
        if (town.food() >= 200 && (town.is_stronghold() || town.is_outpost()) &&
            land_area(world, at) == land_area(world, point)) supply_distance = std::min(supply_distance, distance);
        if (distance > 2500LL * 2500) continue;
        if (town.is_village()) cached[26] += 12;
        if (town.is_outpost()) cached[27] += 16;
        if (town.is_stronghold()) cached[28] += 20;
      }
      cached[12] = in_sight ? scale(target.gold() / 80) : 0;
      cached[13] = in_sight ? scale(target.food() / 80) : 0;
      cached[14] = target.is_village() && explored ? 48 : 0;
      cached[15] = target.is_outpost() && explored ? 48 : 0;
      cached[19] = target.is_stronghold() && explored ? 48 : 0;
      cached[20] = explored && target.independent() ? 32 : 0;
      if (explored && target.is_outpost() && graph != nullptr) {
        for (const auto name : {"ROutpost", "COutpost"}) {
          const auto type = graph->lookup(name);
          if (type != kNoClass && world.class_is_a(target.anchor, type)) cached[20] += 32;
        }
      }
      cached[21] = in_sight ? scale(intact_gates[target.object] * 12) : 0;
      cached[22] = explored ? 48 : -48;
      cached[23] = allied ? 48 : 0;
      cached[24] = scale(isqrt(supply_distance) / 120);
      cached[29] = scale(enemy_offset.x / 40);
      cached[30] = scale(enemy_offset.y / 40);
    }

    auto inputs = cached;
    if (strategic) inputs[25] = (inputs[25] + 2) / 3;
    inputs[8] = scale(isqrt(distance_squared(point, origin)) / 160);
    inputs[11] = scale(company_size * (strategic ? 1 : 2));
    inputs[16] = !sea && cave == kNoObject ? 48 : 0;
    inputs[17] = cave != kNoObject ? 48 : 0;
    inputs[18] = sea ? 48 : 0;
    inputs[31] = use == ObjectiveUse::assault ? 48 : use == ObjectiveUse::resupply ? -48 : 0;
    return neural_objective(weights, inputs);
  };
  const auto tactical_position = [&](Point at, Point origin, int soldiers) {
    ActionObservation observation;
    observation.soldiers = soldiers * (strategic ? 1 : 2);
    observation.distance = travel_cost(origin, at);
    int friendly = soldiers;
    int enemies_near = 0;
    for (const auto& troop : field_troops) {
      const auto distance = distance_squared(troop.at, at);
      if (distance > 1200LL * 1200) continue;
      if (hostile(troop.owner)) {
        ++enemies_near;
        if (distance < 650LL * 650) observation.threats += 3;
      } else if (troop.owner == player || players.are_allied(player, troop.owner)) {
        ++friendly;
      }
    }
    observation.advantage = strength_advantage(friendly, enemies_near);
    observation.threats += enemies_near * 2;
    if (strategic) {
      observation.threats /= 5;
      observation.distance = static_cast<int>(isqrt(distance_squared(origin, at)) / 300);
    }
    return observation;
  };
  const auto belongs = [&](ObjectId unit) {
    const auto* record = heroes->unit(unit);
    return record == nullptr ? kNoObject : record->hero;
  };
  const auto neutral_scout_target = [&](const Settlement& set) {
    if ((!set.is_village() && !set.is_outpost() && !set.is_teuton_tent()) || !set.independent() ||
        !set.can_be_captured || !alive_anchor(set)) return false;
    return std::ranges::none_of(set.holder.units, [&](ObjectId unit) {
      const auto* guard = world.find(unit);
      return guard != nullptr && guard->state.health > 0 && guard->state.owner == set.owner;
    });
  };

  const auto* movement = movement_system(world);
  EnvStore* env = environment == nullptr ? nullptr : &environment->env();
  const auto game_seconds = static_cast<std::int32_t>(std::clamp<GameTime>(
      now / kGameTimeUnitsPerSecond, 0, std::numeric_limits<std::int32_t>::max()));
  std::map<ObjectId, std::int32_t> reserved_return_slots;
  for (const ObjectId id : army.units) {
    const auto* order = active_order(*commands, id);
    const auto scope = EnvScope::for_building(id);
    const auto target = env == nullptr ? kNoObject :
        static_cast<ObjectId>(env->read_int(scope, kReturnTarget));
    const auto stored_task = env == nullptr ? ReforgedArmyTask::none :
        static_cast<ReforgedArmyTask>(env->read_int(scope, kArmyTask));
    const bool returning = order != nullptr && target != kNoObject &&
        ((order->name == kRecall && order->object == target) ||
         (stored_task == ReforgedArmyTask::return_to_base &&
          ((order->verb == "enter" && order->object == target) || order->verb == "teleport")));
    if (returning) {
      if (const auto* town = economy->settlements().for_object(target); town != nullptr) {
        ++reserved_return_slots[town->holder.object];
      }
    }
  }
  const auto task_for_order = [&](ObjectId id, const Command* order) {
    if (order == nullptr) return ReforgedArmyTask::none;
    const auto scope = EnvScope::for_building(id);
    const auto previous_task = env == nullptr ? ReforgedArmyTask::none : static_cast<ReforgedArmyTask>(
        env->read_int(scope, kArmyTask));
    const auto return_target = env == nullptr ? kNoObject : static_cast<ObjectId>(
        env->read_int(scope, kReturnTarget));
    if (return_target != kNoObject &&
        ((order->name == kRecall && order->object == return_target) ||
         (previous_task == ReforgedArmyTask::return_to_base &&
          ((order->verb == "enter" && order->object == return_target) || order->verb == "teleport")))) {
      return ReforgedArmyTask::return_to_base;
    }
    if (order->name == kVillageScout) return ReforgedArmyTask::conquer_village;
    if (order->verb == "retreat") return ReforgedArmyTask::defend;
    if (order->verb == "guard" || order->verb == "hold" || order->verb == "stand_position") {
      return ReforgedArmyTask::hold;
    }
    const Settlement* objective = order->object == kNoObject ? nullptr :
        economy->settlements().for_object(order->object);
    if (objective != nullptr) {
      if (objective->is_village()) return ReforgedArmyTask::conquer_village;
      if (objective->is_outpost()) {
        return hostile(objective->owner) ? ReforgedArmyTask::siege_fort :
                                           ReforgedArmyTask::defend_fort;
      }
      if (objective->is_stronghold() || objective->is_shipyard()) {
        return hostile(objective->owner) ? ReforgedArmyTask::siege_city : ReforgedArmyTask::defend;
      }
    }
    if (order->verb == "attack" || order->verb == "engage" || order->verb == "protect") {
      return ReforgedArmyTask::defend;
    }
    return ReforgedArmyTask::none;
  };
  const auto save_watch = [&](ObjectId id, Point at, std::int32_t signature, std::int32_t since) {
    if (env == nullptr) return;
    const auto scope = EnvScope::for_building(id);
    env->write_int(scope, kWatchPositionX, at.x);
    env->write_int(scope, kWatchPositionY, at.y);
    env->write_int(scope, kWatchOrder, signature);
    env->write_int(scope, kWatchProgressAt, since);
  };

  const auto stalled_entry = [&](const WorldObject& unit, const Command* order) {
    if (order == nullptr || order->verb != "enter" || unit.state.is_held()) return false;
    const auto* town = economy->settlements().for_object(order->object);
    if (town == nullptr || town->owner != player || !town->is_stronghold()) return false;
    const auto* step = movement == nullptr ? nullptr : movement->find(unit.id);
    if (step != nullptr && !step->has_path && step->goto_failed_at != kNoGotoFailure &&
        now - step->goto_failed_at >= 2000) return true;
    if (env == nullptr) return false;
    const auto scope = EnvScope::for_building(unit.id);
    const auto since = env->read_int(scope, kWatchProgressAt);
    const auto at = unit.state.position;
    return since > 0 && game_seconds - since >= 8 &&
           at.x == env->read_int(scope, kWatchPositionX) &&
           at.y == env->read_int(scope, kWatchPositionY);
  };

  // Return stalled or unassigned units before the scout and company passes can
  // claim them. The progress clock is persistent and only game time is used.
  for (const ObjectId id : army.units) {
    const auto* unit = world.find(id);
    if (unit == nullptr) continue;
    if (env != nullptr && in_training(world, *env, id)) {
      set_army_task(*env, id, ReforgedArmyTask::train);
      continue;
    }
    const auto own_order = active_order(*commands, id);
    const ObjectId leader_id = belongs(id);
    const auto* leader = leader_id == kNoObject ? nullptr : world.find(leader_id);
    const auto* leader_order = leader == nullptr ? nullptr : active_order(*commands, leader_id);
    const Command* order = own_order;
    if (leader != nullptr && idle_or_default_move(own_order) &&
        !idle_or_default_move(leader_order)) order = leader_order;

    const auto* holder = economy->settlements().for_object(unit->state.holder);
    if (unit->state.is_held()) {
      if (env != nullptr) {
        set_army_task(*env, id,
                      holder != nullptr && holder->is_outpost() ? ReforgedArmyTask::defend_fort :
                      holder != nullptr && holder->is_stronghold() ? ReforgedArmyTask::defend :
                                                                      ReforgedArmyTask::hold);
        save_watch(id, unit_position(world, *unit), order_signature(order), game_seconds);
      }
      continue;
    }
    // A failed friendly-city entrance is handled during mustering. Sending
    // its commander away from the soldiers resets their assembly loop.
    if (stalled_entry(*unit, own_order)) continue;
    if (unit->state.health <= 0 || unit->state.flags.unspawned || unit->state.flags.no_ai ||
        unit->state.flags.commands_disabled || unit->state.flags.hidden || unit->state.flags.in_air ||
        held_by_carrier(world, id)) continue;

    ReforgedArmyTask task = task_for_order(id, order);
    if (task == ReforgedArmyTask::none && env != nullptr && order == nullptr) {
      const auto* fighter = combat->find(id);
      const auto* enemy = fighter == nullptr ? nullptr : world.find(fighter->target);
      if (enemy != nullptr && enemy->state.health > 0 && !enemy->state.is_held() &&
          hostile(enemy->state.owner) && distance_squared(unit_position(world, *unit),
                                                        unit_position(world, *enemy)) <= 700LL * 700) {
        task = ReforgedArmyTask::defend;
      }
    }
    if (env != nullptr) set_army_task(*env, id, task);

    const auto* fighter = combat->find(id);
    const auto* enemy = fighter == nullptr ? nullptr : world.find(fighter->target);
    if (enemy != nullptr && enemy->state.health > 0 && !enemy->state.is_held() &&
        hostile(enemy->state.owner) && distance_squared(unit_position(world, *unit),
                                                       unit_position(world, *enemy)) <= 700LL * 700) {
      if (env != nullptr) save_watch(id, unit_position(world, *unit), order_signature(order), game_seconds);
      continue;
    }
    const auto* move = movement == nullptr ? nullptr : movement->find(id);
    const auto* formation = leader_id == kNoObject || movement == nullptr ? nullptr :
        movement->formation(leader_id);
    if (move != nullptr && move->form_aimed && move->party == leader_id && formation != nullptr &&
        formation->path && formation->going_on) continue;

    const bool idle = idle_or_default_move(order);
    const bool moving_order = order != nullptr &&
        ((order->verb == "move" && order->arg_kind != CommandArgKind::none) ||
         order->verb == "advance" || order->verb == "retreat" || order->verb == "enter");
    if (!idle && !moving_order) {
      if (env != nullptr) save_watch(id, unit_position(world, *unit), order_signature(order), game_seconds);
      continue;
    }

    const Point at = unit_position(world, *unit);
    const auto scope = EnvScope::for_building(id);
    auto signature = order_signature(order);
    signature ^= static_cast<std::int32_t>(task) * 16777619;
    const auto watched_x = env == nullptr ? at.x : env->read_int(scope, kWatchPositionX);
    const auto watched_y = env == nullptr ? at.y : env->read_int(scope, kWatchPositionY);
    const auto watched_order = env == nullptr ? signature : env->read_int(scope, kWatchOrder);
    const auto progress_at = env == nullptr ? game_seconds : env->read_int(scope, kWatchProgressAt);
    if (env == nullptr || progress_at == 0 || watched_x != at.x || watched_y != at.y ||
        watched_order != signature) {
      if (env != nullptr) save_watch(id, at, signature, game_seconds);
      continue;
    }
    if (static_cast<GameTime>(game_seconds - progress_at) * kGameTimeUnitsPerSecond <
        kStrandedTimeout) continue;

    const auto area = land_area(world, at);
    if (area == kNoLsa) {
      if (env != nullptr) save_watch(id, at, signature, game_seconds);
      continue;
    }
    ObjectId blocked = kNoObject;
    if (order != nullptr && order->verb == "enter") blocked = order->object;
    if (task == ReforgedArmyTask::return_to_base && env != nullptr) {
      blocked = static_cast<ObjectId>(env->read_int(scope, kReturnTarget));
    }
    const Settlement* depot = nullptr;
    ObjectId entrance = kNoObject;
    std::int64_t best = std::numeric_limits<std::int64_t>::max();
    for (const auto& town : economy->settlements().all()) {
      if (town.owner != player || !alive_anchor(town) || town.anchor == blocked ||
          (!town.is_stronghold() && !town.is_outpost()) || town.holder.max_units <= 0 ||
          static_cast<std::int64_t>(town.holder.count()) + reserved_return_slots[town.holder.object] >=
              town.holder.max_units) continue;
      const Point destination = world.resolve_position(town.anchor);
      const LsaId destination_area = land_area(world, destination);
      const ObjectId cave = destination_area == area ? kNoObject : tunnel_to(world, area, destination_area);
      if (destination_area != area && cave == kNoObject) continue;
      const Point route_end = cave == kNoObject ? destination : world.resolve_position(cave);
      const std::int64_t distance = distance_squared(at, route_end);
      const std::int64_t cost = distance + (town.is_stronghold() ? 0 : 500LL * 500) +
                                (cave == kNoObject ? 0 : 2000LL * 2000);
      if (cost >= best) continue;
      depot = &town;
      entrance = cave;
      best = cost;
    }

    bool issued = false;
    if (depot != nullptr) {
      if (leader != nullptr && leader_id != id) (void)heroes->detach(world, id);
      if (entrance != kNoObject) {
        issued = send_to_object(world, *commands, id, "teleport", entrance);
      } else if (distance_squared(at, world.resolve_position(depot->anchor)) <= 350LL * 350) {
        issued = send_to_object(world, *commands, id, "enter", depot->anchor);
      } else {
        issued = send_to_point(world, *commands, id, "move", world.resolve_position(depot->anchor),
                               depot->anchor, kRecall);
      }
    }
    if (issued) {
      if (env != nullptr) {
        set_army_task(*env, id, ReforgedArmyTask::return_to_base);
        env->write_int(scope, kReturnTarget, static_cast<std::int32_t>(depot->anchor));
        save_watch(id, at, order_signature(active_order(*commands, id)), game_seconds);
      }
      ++stats_[player].army_orders;
      ++reserved_return_slots[depot->holder.object];
    } else if (env != nullptr) {
      set_army_task(*env, id, ReforgedArmyTask::hold);
      save_watch(id, at, signature, game_seconds);
    }
  }

  // Each scout's order names its target. Use live queues as reservations so
  // there is one scout per settlement after saves, reloads and unit deaths.
  std::vector<ObjectId> scouts;
  std::vector<ObjectId> reserved;
  std::vector<ObjectId> scout_candidates = army.units;
  for (const ObjectId id : scout_candidates) {
    const auto* order = active_order(*commands, id);
    if (order == nullptr || order->name != kVillageScout) continue;
    const auto* village = economy->settlements().for_object(order->object);
    if (village == nullptr || !neutral_scout_target(*village)) continue;
    scouts.push_back(id);
    reserved.push_back(village->anchor);
  }
  const bool has_land_areas = world.lsa().size() != 0;
  // Garrison at least four soldiers in each stronghold for its wall towers.
  std::map<ObjectId, std::int32_t> available;
  for (const auto& town : economy->settlements().all()) {
    if (town.owner != player || !town.is_stronghold()) continue;
    auto& count = available[town.holder.object];
    for (const auto id : town.holder.units) {
      const auto* unit = world.find(id);
      if (unit == nullptr || unit->state.owner != player || !unit->state.flags.is_unit ||
          unit->state.health <= 0 || belongs(id) != kNoObject || heroes->is_hero(id)) continue;
      ++count;
      if (std::ranges::find(scout_candidates, id) == scout_candidates.end()) scout_candidates.push_back(id);
    }
    count = std::max(0, count - 4);
  }
  for (const ObjectId id : scouts) {
    if (const auto* unit = world.find(id); unit != nullptr) {
      if (auto found = available.find(unit->state.holder); found != available.end()) {
        found->second = std::max(0, found->second - 1);
      }
    }
  }
  while (scouts.size() < static_cast<std::size_t>(std::clamp(policy.village_scout_limit, 1, 8))) {
    ObjectId scout = kNoObject;
    const Settlement* goal = nullptr;
    struct NearbyScout { ObjectId id; Point at; std::int64_t distance; std::int64_t cost; };
    std::map<ObjectId, NearbyScout> nearest_scouts;
    std::int64_t closest = std::numeric_limits<std::int64_t>::max();
    for (const ObjectId id : scout_candidates) {
      const auto* unit = world.find(id);
      if (unit == nullptr || unit->state.flags.is_hero || is_mage(world, unit->class_index) ||
          (env != nullptr && in_training(world, *env, id)) ||
          belongs(id) != kNoObject ||
          std::ranges::find(scouts, id) != scouts.end()) continue;
      if (unit->state.is_held()) {
        const auto holder = available.find(unit->state.holder);
        if (holder == available.end() || holder->second <= 0) continue;
      }
      const auto* order = active_order(*commands, id);
      if (!idle_or_default_move(order) || travelling(order)) continue;
      const auto at = unit->state.is_held() ? world.resolve_position(unit->state.holder) :
                                             unit_position(world, *unit);
      const auto area = land_area(world, at);
      for (const auto& village : economy->settlements().all()) {
        if (!neutral_scout_target(village) ||
            std::ranges::find(reserved, village.anchor) != reserved.end()) continue;
        const auto centre = world.resolve_position(village.anchor);
        if (has_land_areas && (area == kNoLsa || land_area(world, centre) != area)) continue;
        const auto distance = distance_squared(at, centre);
        if (rank_spatially || tactics != nullptr) {
          const auto maximum = std::max(1, combat->max_health(id));
          const auto cost = isqrt(distance) + (tactics == nullptr ? 0 :
              500LL * (maximum - std::min(maximum, unit->state.health)) / maximum);
          const NearbyScout candidate{id, at, distance, cost};
          const auto [entry, inserted] = nearest_scouts.try_emplace(village.anchor, candidate);
          if (!inserted && cost < entry->second.cost) entry->second = candidate;
          continue;
        }
        if (distance >= closest) continue;
        closest = distance;
        scout = id;
        goal = &village;
      }
    }
    for (const auto& [anchor, candidate] : nearest_scouts) {
      const auto* village = economy->settlements().for_object(anchor);
      const auto position = world.resolve_position(village->anchor);
      const int tactical = tactics == nullptr ? 0 : action_value(*tactics, ArmyAction::scout,
          tactical_position(position, candidate.at, 1));
      if (!strategic && tactics != nullptr && tactical <= 0) continue;
      const auto spatial = spatial_value(*village, candidate.at, 1, kNoObject, false, ObjectiveUse::explore);
      int expansion = 0;
      if (strategic) {
        CampaignInputs x{};
        std::copy_n(view.output.begin() + 10, 16, x.begin());
        std::copy_n(view.map.begin() + 32 + 8 * sector(position, world), 8, x.begin() + 16);
        x[33] = village->is_village() ? 48 : 0;
        x[34] = (village->is_outpost() || village->is_teuton_tent()) ? 48 : 0;
        x[36] = 1;
        x[37] = static_cast<int>(isqrt(candidate.distance) / 400);
        x[43] = view.map[9];
        x[44] = view.map[27];
        x[45] = visible(position) ? village->food() / 40 : 0;
        x[47] = tactical;
        x[48] = static_cast<int>(spatial);
        x[61] = view.map[10];
        x[62] = x[33] ? std::max(view.map[10], 48 - view.map[4] * 3) : 0;
        expansion = neural_campaign(weights, x) + (view.intent == 1 ? 48 : 0);
        if (tactical + expansion + spatial < -48) continue;
      }
      const auto priority = isqrt(candidate.distance) - 24 * spatial - 20 * tactical - 32 * expansion;
      if (priority >= closest) continue;
      closest = priority;
      scout = candidate.id;
      goal = village;
    }
    if (goal == nullptr || !send_to_point(world, *commands, scout, "move",
                                         world.resolve_position(goal->anchor), goal->anchor)) break;
    scouts.push_back(scout);
    reserved.push_back(goal->anchor);
    if (env != nullptr) set_army_task(*env, scout, ReforgedArmyTask::conquer_village);
    if (const auto* unit = world.find(scout); unit != nullptr) {
      if (auto held = available.find(unit->state.holder); held != available.end()) {
        held->second = std::max(0, held->second - 1);
      }
    }
    ++stats_[player].army_orders;
  }

  if (army.units.empty()) return;
  std::vector<ObjectId> leaders;
  for (const auto id : army.units) {
    const auto* unit = world.find(id);
    if (unit == nullptr || !unit->state.flags.is_hero) continue;
    // Recruits are spawned after HeroSystem::start has registered the map's heroes.
    (void)heroes->register_hero(world, id);
    leaders.push_back(id);
  }
  const auto marching_company = [&](ObjectId leader) {
    const auto* captain = world.find(leader);
    if (captain == nullptr || captain->state.is_held()) return false;
    const auto* form = movement == nullptr ? nullptr : movement->formation(leader);
    return form != nullptr && form->path && form->going_on;
  };
  auto recruits = army.units;
  std::stable_partition(recruits.begin(), recruits.end(), [&](ObjectId id) {
    return is_mage(world, world.find(id)->class_index);
  });
  for (const auto id : recruits) {
    if (env != nullptr && in_training(world, *env, id)) continue;
    if (heroes->is_hero(id) || belongs(id) != kNoObject || std::ranges::find(scouts, id) != scouts.end()) continue;
    const auto* unit = world.find(id);
    const auto* order = active_order(*commands, id);
    if (environment != nullptr) {
      auto& env = environment->env();
      const auto scope = EnvScope::for_building(id);
      const ObjectId reserve = static_cast<ObjectId>(env.read_int(scope, kOutpostReserve));
      if (reserve != kNoObject) {
        const auto* fort = economy->settlements().for_object(reserve);
        if (unit != nullptr && fort != nullptr && fort->is_outpost() && fort->owner == player &&
            unit->state.holder == fort->holder.object) continue;
        env.write_int(scope, kOutpostReserve, 0);
      }
    }
    if (unit == nullptr) continue;
    const bool entering = order != nullptr && order->verb == "enter" && !unit->state.is_held();
    const bool blocked_entry = stalled_entry(*unit, order);
    if (travelling(order) || (order != nullptr &&
        (order->verb == "build_catapult" || order->verb == "train" || order->verb == "learn" ||
         (order->verb == "move" && order->arg_kind != CommandArgKind::none) ||
         order->verb == "attack" || order->verb == "engage" ||
         order->verb == "capture" || (entering && !blocked_entry) ||
         order->verb == "retreat"))) continue;
    const auto* fighter = combat->find(id);
    const auto* target = fighter == nullptr ? nullptr : world.find(fighter->target);
    if (target != nullptr && target->state.health > 0 && !target->state.is_held() &&
        hostile(target->state.owner) &&
        distance_squared(unit_position(world, *unit), unit_position(world, *target)) <= 700LL * 700) continue;
    const ObjectId holder = unit->state.holder;
    auto retained = available.find(holder);
    if (retained != available.end() && retained->second == 0) continue;
    const auto at = unit_position(world, *unit);
    const auto area = land_area(world, at);
    const auto* camp = unit->state.is_held() ? economy->settlements().for_object(holder) : nullptr;
    const bool camp_recruit = camp && camp->owner == player && camp->is_teuton_tent();
    ObjectId closest_hero = kNoObject;
    bool closest_is_local = false;
    std::int64_t closest = camp_recruit ? std::numeric_limits<std::int64_t>::max() : 650LL * 650;
    for (const auto candidate : leaders) {
      const auto* leader = world.find(candidate);
      const auto* record = heroes->hero(candidate);
      const auto* leader_order = active_order(*commands, candidate);
      const bool commander_blocked = leader != nullptr && stalled_entry(*leader, leader_order);
      if (leader == nullptr || record == nullptr || (marching_company(candidate) && !commander_blocked) ||
          travelling(leader_order) ||
          (leader_order != nullptr && (((leader_order->verb == "move" || leader_order->verb == "advance") &&
            leader_order->arg_kind != CommandArgKind::none) ||
            (leader_order->verb == "enter" && !leader->state.is_held() && !commander_blocked) ||
            leader_order->verb == "retreat" || leader_order->verb == "attack" ||
            leader_order->verb == "engage" || leader_order->verb == "capture" ||
            leader_order->name == kSiegeApproach)) ||
          (environment != nullptr && (environment->env().read_int(
              EnvScope::for_building(candidate), kSiegeEngine) != 0 ||
              environment->env().read_object(EnvScope::for_building(candidate), kNavalShip) != kNoObject)) ||
          record->army.size() >= static_cast<std::size_t>(std::max(0, heroes->max_army(world, candidate)))) continue;
      if (!camp_recruit && unit->state.is_held() && leader->state.is_held() && holder != leader->state.holder) continue;
      if (blocked_entry && leader->state.is_held()) {
        const auto* home = economy->settlements().for_object(leader->state.holder);
        if (home == nullptr || order->object != home->anchor) continue;
      }
      if (is_mage(world, unit->class_index) && std::ranges::count_if(record->army, [&](ObjectId id) {
            const auto* support = world.find(id);
            return support != nullptr && is_mage(world, support->class_index);
          }) >= 2) continue;
      const auto centre = unit_position(world, *leader);
      if (land_area(world, centre) != area) continue;
      const auto distance = distance_squared(at, centre);
      const bool local = unit->state.is_held() && leader->state.is_held() &&
                         holder == leader->state.holder;
      if ((closest_hero != kNoObject && closest_is_local && !local) ||
          ((closest_hero == kNoObject || closest_is_local == local) && distance >= closest)) continue;
      closest = distance;
      closest_hero = candidate;
      closest_is_local = local;
    }
    if (closest_hero != kNoObject) {
      const auto* leader = world.find(closest_hero);
      if (leader == nullptr) continue;
      // Send reinforcements out of a captured tent instead of pulling the
      // entire hero army back into it. Attach only once they meet.
      if (camp_recruit && holder != leader->state.holder) {
        const auto* destination = economy->settlements().for_object(leader->state.holder);
        if (leader->state.is_held() && destination && destination->owner == player) {
          if (send_to_object(world, *commands, id, "enter", destination->anchor)) ++stats_[player].army_orders;
        } else if (!leader->state.is_held() &&
                   send_to_point(world, *commands, id, "move", unit_position(world, *leader), closest_hero, kRecall)) {
          ++stats_[player].army_orders;
        }
        continue;
      }
      if (blocked_entry || (unit->state.is_held() == leader->state.is_held() &&
          (!unit->state.is_held() || holder == leader->state.holder))) {
        if (heroes->attach(world, id, closest_hero)) {
          if (retained != available.end()) --retained->second;
          // A blocked doorway need not prevent assignment. The next
          // formation order gathers these troops from outside the city.
          if (blocked_entry) (void)commands->set_command(world, id, "idle", Command{});
          if (stalled_entry(*leader, active_order(*commands, leader->id))) {
            (void)commands->set_command(world, leader->id, "idle", Command{});
          }
        }
        continue;
      }
      if (unit->state.is_held() && !leader->state.is_held()) {
        const auto* settlement = economy->settlements().for_object(holder);
        const bool full = settlement != nullptr && settlement->holder.max_units > 0 &&
                          settlement->holder.count() >= settlement->holder.max_units;
        if (full) {
          if (heroes->attach(world, id, closest_hero)) {
            if (send_to_point(world, *commands, id, "move", unit_position(world, *leader), closest_hero,
                              kRecall)) {
              if (retained != available.end()) --retained->second;
              ++stats_[player].army_orders;
            } else {
              (void)heroes->detach(world, id);
            }
          }
        } else if (settlement != nullptr &&
                   send_to_object(world, *commands, closest_hero, "enter", settlement->anchor)) {
          ++stats_[player].army_orders;
        }
      } else if (!unit->state.is_held() && leader->state.is_held()) {
        const auto* settlement = economy->settlements().for_object(leader->state.holder);
        if (settlement != nullptr && send_to_object(world, *commands, id, "enter", settlement->anchor)) {
          ++stats_[player].army_orders;
        }
      }
    }
  }

  std::map<std::pair<LsaId, LsaId>, ObjectId> tunnels;
  const auto find_tunnel = [&](LsaId from, LsaId to) {
    const auto [slot, inserted] = tunnels.try_emplace({from, to}, kNoObject);
    if (inserted) slot->second = tunnel_to(world, from, to);
    return slot->second;
  };

  // Keep separated company members attached to a nearby halted leader. The
  // watchdog above handles true no-task and no-progress recovery.
  for (const auto id : army.units) {
    const auto* unit = world.find(id);
    if (unit == nullptr || unit->state.is_held() || unit->state.flags.is_hero ||
        std::ranges::find(scouts, id) != scouts.end()) continue;
    const auto* move = movement == nullptr ? nullptr : movement->find(id);
    if (move != nullptr && move->has_path) continue;
    const auto* order = active_order(*commands, id);
    if (travelling(order) || (order != nullptr && !idle_or_default_move(order))) continue;
    const auto* fighter = combat->find(id);
    const auto* enemy = fighter == nullptr ? nullptr : world.find(fighter->target);
    if (enemy != nullptr && enemy->state.health > 0 && !enemy->state.is_held() &&
        hostile(enemy->state.owner) &&
        distance_squared(unit->state.position, enemy->state.position) <= 700LL * 700) continue;

    const auto from = unit_position(world, *unit);
    const auto leader_id = belongs(id);
    const auto* leader = world.find(leader_id);
    if (leader != nullptr && leader->state.health > 0) {
      const auto rally = unit_position(world, *leader);
      const auto separation = distance_squared(from, rally);
      if (separation <= 650LL * 650 || held_by_carrier(world, leader_id)) continue;
      // A formed marcher already has a station. A stranded member rallies
      // locally while the column is moving, or rejoins a nearby halted hero.
      if (move != nullptr && move->form_aimed && move->party == leader_id &&
          marching_company(leader_id)) continue;
      const auto* leader_order = active_order(*commands, leader_id);
      if (!marching_company(leader_id) && !travelling(leader_order) &&
          (leader_order == nullptr || (leader_order->verb != "attack" && leader_order->verb != "retreat")) &&
          separation <= 1450LL * 1450 && land_area(world, rally) == land_area(world, from)) {
        if (leader->state.is_held()) {
          const auto* home = economy->settlements().for_object(leader->state.holder);
          if (home != nullptr && send_to_object(world, *commands, id, "enter", home->anchor)) {
            ++stats_[player].army_orders;
          }
        } else if (send_to_point(world, *commands, id, "move", rally, leader_id, kRecall)) {
          ++stats_[player].army_orders;
        }
        continue;
      }
    }
  }

  const auto open_field_target = [&](Point centre, LsaId area) {
    ObjectId target = kNoObject;
    std::int64_t closest = std::numeric_limits<std::int64_t>::max();
    for (const auto& unit : world.objects()) {
      if (!unit.state.flags.is_unit || unit.state.is_held() || unit.state.flags.unspawned ||
          unit.state.flags.hidden || unit.state.flags.in_air || unit.state.health <= 0 ||
          !hostile(unit.state.owner) || land_area(world, unit.state.position) != area) continue;
      if (unit.object != nullptr && unit.object->is_a(NativeClass::wagon)) continue;
      if (tactics != nullptr && !visible(unit.state.position)) continue;
      const auto* fighter = combat->find(unit.id);
      if (fighter == nullptr || combat->attack_of(*fighter) <= 0 ||
          combat->profile(unit.class_index).water_unit) continue;
      const auto distance = distance_squared(centre, unit.state.position);
      const auto cost = tactics == nullptr ? distance :
          isqrt(distance) - 20 * action_value(*tactics, ArmyAction::engage, {
              .distance = travel_cost(centre, unit.state.position),
              .health = static_cast<int>(64LL * unit.state.health / std::max(1, combat->max_health(unit.id))),
              .readiness = unit.state.flags.is_hero ? 24 : 0});
      if (cost < closest) {
        closest = cost;
        target = unit.id;
      }
    }
    return target;
  };

  // Loose troops stay available for recruitment, scouting and local defense.
  // The small no-hero case also covers maps without an arena or recruitable hero.
  if (leaders.empty()) {
    const auto centre = army.centre();
    const auto area = land_area(world, centre);
    const auto target = open_field_target(centre, area);
    if (target == kNoObject) return;
    const auto position = world.resolve_position(target);
    const auto defense = static_cast<std::int64_t>(policy.defend_radius) * policy.defend_radius;
    std::vector<ObjectId> defenders;
    for (const auto id : army.units) {
      const auto* unit = world.find(id);
      if (unit == nullptr || unit->state.is_held() || std::ranges::find(scouts, id) != scouts.end() ||
          land_area(world, unit->state.position) != area ||
          distance_squared(unit->state.position, position) > defense) continue;
      defenders.push_back(id);
    }
    if (defenders.empty()) return;
    std::int64_t friendly_power = 0;
    for (const ObjectId id : defenders) {
      const auto* fighter = combat->find(id);
      if (fighter != nullptr && fighter->alive) friendly_power += strength(*combat, *fighter);
    }
    const auto* enemy = world.find(target);
    if (enemy == nullptr) return;
    const auto enemy_power = collect_army(world, *combat, enemy->state.owner, position,
                                          policy.defend_radius, true).power;
    if (tactics != nullptr) {
      auto candidate = tactical_position(position, centre, static_cast<int>(defenders.size()));
      candidate.advantage = strength_advantage(friendly_power, enemy_power);
      if (action_value(*tactics, ArmyAction::engage, candidate) <= 0) return;
    }
    if (!reforged_action_score(static_cast<std::int32_t>(defenders.size()), friendly_power,
                               enemy_power, 1, policy.attack_strength_percent).allowed) return;
    ScriptOrderVerifier verifier(session_->scheduler(), session_->host_context());
    if (issue_default_order(world, commands->table(), defenders, {position, target},
                            OrderMode::replace, false, player, &verifier).issued > 0) {
      ++stats_[player].enemy_targets;
      ++stats_[player].army_orders;
    }
    return;
  }

  // Only city campaigns set the rival; local conquests must not replace it.
  const auto scope = EnvScope::for_player(player_to_script(player));
  constexpr std::string_view rival_key = "Reforged Campaign Rival";
  const int saved_rival = environment == nullptr ? 0 : environment->env().read_int(scope, rival_key);
  PlayerId campaign_rival = saved_rival > 0 && saved_rival <= kNeutralWildlife &&
                           hostile(static_cast<PlayerId>(saved_rival - 1))
                               ? static_cast<PlayerId>(saved_rival - 1) : kNoPlayer;
  if (campaign_rival != kNoPlayer && std::ranges::none_of(economy->settlements().all(), [&](const auto& town) {
        return town.owner == campaign_rival && town.is_stronghold() && town.can_be_captured &&
               alive_anchor(town);
      })) campaign_rival = kNoPlayer;
  if (environment != nullptr && campaign_rival == kNoPlayer && saved_rival != 0) {
    environment->env().write_int(scope, rival_key, 0);
  }

  auto* feeder = feeder_of(world);
  std::vector<ObjectId> resupplying;
  if (feeder && env && !has_override_[player] && is_neural_ai_profile(players.setup(player).ai_script)) {
    for (const auto leader : leaders) {
      if (company_supply(world, *economy, *commands, *heroes, *feeder, *env, weights, leader, now))
        resupplying.push_back(leader);
    }
  }
  std::vector<LsaId> transport_seas;
  const auto add_transport_sea = [&](LsaId sea) {
    if (world.lsa().water(sea) && std::ranges::find(transport_seas, sea) == transport_seas.end()) {
      transport_seas.push_back(sea);
    }
  };
  for (const auto& town : economy->settlements().all()) {
    if (town.is_shipyard() && live_owned(world, town.anchor, player)) {
      add_transport_sea(central_water_lsa(world, town));
    }
  }
  for (const auto& object : world.objects()) {
    if (object.object != nullptr && object.object->is_a(NativeClass::ship) &&
        live_owned(world, object.id, player) && !object.state.is_held()) {
      add_transport_sea(world.lsa().at_or_near(object.state.position));
    }
  }
  const auto score_for_objective = [&](ObjectId leader_id, const HeroRecord& company,
                                       const Settlement& objective, std::int64_t defender_power) {
    const auto* env = environment == nullptr ? nullptr : &environment->env();
    return score_company_for_objective(world, *combat, *heroes, *economy, env, leader_id,
                                       company, objective, defender_power, policy);
  };
  const auto company_training = [&](const WorldObject& leader, const HeroRecord& company) {
    return env != nullptr && leader.state.is_held() &&
           std::ranges::any_of(company.army, [&](ObjectId member) {
             return in_training(world, *env, member);
           });
  };
  std::vector<ObjectId> fort_defenders;
  std::vector<ObjectId> released_fort_defenders;
  for (const ObjectId leader_id : leaders) {
    const auto* leader = world.find(leader_id);
    const auto* company = heroes->hero(leader_id);
    if (leader == nullptr || company == nullptr || company_training(*leader, *company)) continue;
    const auto siege_scope = EnvScope::for_building(leader_id);
    if (env != nullptr && env->read_object(siege_scope, kNavalShip) != kNoObject) continue;
    const ObjectId assigned_fort = env == nullptr ? kNoObject : static_cast<ObjectId>(
        env->read_int(siege_scope, kDefenseFort));
    const auto* order = active_order(*commands, leader_id);
    const auto* ordered_settlement = order == nullptr ? nullptr : economy->settlements().for_object(order->object);
    const bool assigned_to_base = env != nullptr && static_cast<ReforgedArmyTask>(
        env->read_int(siege_scope, kArmyTask)) == ReforgedArmyTask::return_to_base;
    const bool active_siege = env != nullptr && static_cast<ObjectId>(
        env->read_int(siege_scope, kSiegeEngine)) != kNoObject;
    const bool protects_city = ordered_settlement != nullptr &&
        (ordered_settlement->is_stronghold() || ordered_settlement->is_shipyard());
    const bool protects_assault = ordered_settlement != nullptr && hostile(ordered_settlement->owner) &&
        (order->verb == "attack" || order->verb == "capture");
    if (travelling(order) || (order != nullptr && order->name == kSiegeApproach) ||
        assigned_to_base || active_siege || protects_city ||
        protects_assault) continue;

    const Point centre = unit_position(world, *leader);
    const LsaId from_area = land_area(world, centre);
    if (from_area == kNoLsa) continue;
    const Settlement* threatened_fort = nullptr;
    Army threat;
    ObjectId threat_target = kNoObject;
    ObjectId bombardment = kNoObject;
    std::int64_t closest_fort = std::numeric_limits<std::int64_t>::max();
    for (const Settlement& fort : economy->settlements().all()) {
      if (fort.owner != player || !fort.is_outpost() || !alive_anchor(fort)) continue;
      const Point position = world.resolve_position(fort.anchor);
      const LsaId fort_area = land_area(world, position);
      if (fort_area != from_area && tunnel_to(world, from_area, fort_area) == kNoObject) continue;
      Army nearby;
      ObjectId nearest_enemy = kNoObject;
      std::int64_t nearest_enemy_distance = std::numeric_limits<std::int64_t>::max();
      for (PlayerId enemy_owner = 0; enemy_owner < kNeutralWildlife; ++enemy_owner) {
        if (!hostile(enemy_owner)) continue;
        const Army enemy = collect_army(world, *combat, enemy_owner, position,
                                        tactics == nullptr ? policy.defend_radius :
                                            std::max(1850, policy.defend_radius), true, tactics == nullptr);
        nearby.power += enemy.power;
        nearby.units.insert(nearby.units.end(), enemy.units.begin(), enemy.units.end());
        for (const ObjectId enemy_id : enemy.units) {
          const auto* unit = world.find(enemy_id);
          if (unit == nullptr) continue;
          const auto distance = distance_squared(position, unit_position(world, *unit));
          if (distance < nearest_enemy_distance) {
            nearest_enemy = enemy_id;
            nearest_enemy_distance = distance;
          }
        }
      }
      ObjectId siege_engine = kNoObject;
      for (const auto& engine : world.objects()) {
        if (!hostile(engine.state.owner) || engine.state.health <= 0 || !engine.state.flags.built ||
            engine.object == nullptr || !engine.object->is_a(NativeClass::catapult)) continue;
        const auto* order = active_order(*commands, engine.id);
        if (engine.state.catapult_target == fort.anchor ||
            (order != nullptr && order->verb == "attack_ground" &&
             distance_squared(order->point, position) <= 180LL * 180)) {
          siege_engine = engine.id;
          break;
        }
      }
      if (nearby.units.empty() && siege_engine == kNoObject) continue;
      auto distance = distance_squared(centre, position);
      if (tactics != nullptr) {
        auto observation = tactical_position(position, centre, static_cast<int>(company->army.size()));
        observation.readiness = siege_engine == kNoObject ? 24 : 48;
        const auto defend = action_value(*tactics, ArmyAction::advance, observation);
        if (defend <= 0 && assigned_fort != fort.anchor && siege_engine == kNoObject) continue;
        distance = isqrt(distance) - 24 * defend;
      }
      if (distance >= closest_fort) continue;
      threatened_fort = &fort;
      threat = std::move(nearby);
      threat_target = nearest_enemy;
      bombardment = siege_engine;
      closest_fort = distance;
    }

    if (threatened_fort == nullptr) {
      if (assigned_fort == kNoObject) continue;
      const Settlement* fort = economy->settlements().for_object(assigned_fort);
      if (env != nullptr) env->write_int(siege_scope, kDefenseFort, 0);
      if (fort == nullptr || !fort->is_outpost() || fort->owner != player) continue;
      if (leader->state.is_held() && leader->state.holder == fort->holder.object) {
        const Point exit_toward = world.resolve_position(fort->anchor);
        for (const ObjectId member_id : company->army) {
          const auto* member = world.find(member_id);
          if (member == nullptr || !member->state.is_held() ||
              member->state.holder != fort->holder.object) continue;
          if (send_to_point(world, *commands, member_id, "move", exit_toward)) {
            ++stats_[player].army_orders;
          }
        }
        if (send_to_point(world, *commands, leader_id, "move", exit_toward)) {
          ++stats_[player].army_orders;
        }
        released_fort_defenders.push_back(leader_id);
      } else if (order != nullptr && order->verb == "enter" && order->object == fort->anchor) {
        (void)send_to_point(world, *commands, leader_id, "move", centre);
      }
      continue;
    }

    const auto force = assess_deployable_company(world, *combat, *heroes, *economy, env,
                                                 leader_id, *company, threatened_fort->anchor);
    bool can_intercept = reforged_action_score(
        force.soldiers, force.power, threat.power, 1, policy.attack_strength_percent).allowed;
    std::vector<ObjectId> local_company{leader_id};
    const auto fort_position = world.resolve_position(threatened_fort->anchor);
    for (const ObjectId member_id : company->army) {
      const auto* member = world.find(member_id);
      const auto* fighter = combat->find(member_id);
      if (member == nullptr || fighter == nullptr || !fighter->alive || member->state.owner != player ||
          !member->state.flags.is_unit || member->state.health <= 0 || member->state.flags.unspawned ||
          member->state.flags.hidden || member->state.flags.in_air || held_by_carrier(world, member_id)) continue;
      const bool already_garrisoned = member->state.is_held() &&
          member->state.holder == threatened_fort->holder.object;
      if (!already_garrisoned && (member->state.is_held() ||
          land_area(world, unit_position(world, *member)) != from_area ||
          distance_squared(centre, unit_position(world, *member)) > 1200LL * 1200)) continue;
      local_company.push_back(member_id);
    }
    std::int32_t additional_places = 0;
    for (const ObjectId member_id : local_company) {
      const auto* member = world.find(member_id);
      if (member != nullptr && (!member->state.is_held() ||
          member->state.holder != threatened_fort->holder.object)) ++additional_places;
    }
    if (tactics != nullptr) {
      const auto target = world.state(threat_target == kNoObject ? bombardment : threat_target);
      auto position = target == nullptr ? fort_position : target->position;
      auto sortie = tactical_position(position, centre, force.soldiers);
      sortie.advantage = strength_advantage(force.power, threat.power);
      sortie.readiness = bombardment == kNoObject ? 18 : 48;
      const auto sortie_score = action_value(*tactics, ArmyAction::engage, sortie);
      auto perimeter = tactical_position(fort_position, centre, force.soldiers);
      perimeter.readiness = 36;
      const auto hold_score = action_value(*tactics, ArmyAction::advance, perimeter);
      const bool within_perimeter = target != nullptr &&
          distance_squared(position, fort_position) <= 600LL * 600;
      can_intercept = force.soldiers > 0 &&
          sortie_score > (within_perimeter || bombardment != kNoObject ? 0 : hold_score) &&
          (bombardment == kNoObject || sortie.advantage >= -14);
    }
    if (bombardment != kNoObject) {
      if (can_intercept) {
        if (threat_target == kNoObject) threat_target = bombardment;
      } else {
        const auto* engine = world.state(bombardment);
        const Point away{fort_position.x - engine->position.x, fort_position.y - engine->position.y};
        const Settlement* refuge = nullptr;
        auto shortest = std::numeric_limits<std::int64_t>::max();
        for (const auto& town : economy->settlements().all()) {
          if (town.id == threatened_fort->id || town.owner != player ||
              (!town.is_outpost() && !town.is_stronghold()) || !alive_anchor(town) ||
              town.holder.max_units - town.holder.count() < static_cast<int>(local_company.size())) continue;
          const auto at = world.resolve_position(town.anchor);
          if (land_area(world, at) != from_area ||
              1LL * (at.x - fort_position.x) * away.x + 1LL * (at.y - fort_position.y) * away.y < 0) continue;
          const auto distance = distance_squared(centre, at);
          if (distance < shortest) {
            refuge = &town;
            shortest = distance;
          }
        }
        Command evacuate;
        evacuate.name = kHeroEscape;
        evacuate.arg_kind = CommandArgKind::object;
        if (refuge != nullptr) evacuate.object = refuge->anchor;
        if (refuge != nullptr && commands->set_command(world, leader_id, "enter", evacuate) != 0) {
          if (env != nullptr) env->erase(siege_scope, kDefenseFort);
          ++stats_[player].army_orders;
          fort_defenders.push_back(leader_id);
          continue;
        }
      }
    }
    const bool fits = threatened_fort->holder.max_units > 0 &&
        threatened_fort->holder.count() + additional_places <= threatened_fort->holder.max_units;
    if (env != nullptr) env->write_int(siege_scope, kDefenseFort,
                                       static_cast<std::int32_t>(threatened_fort->anchor));
    for (const ObjectId member_id : local_company) {
      if (env != nullptr) set_army_task(*env, member_id, ReforgedArmyTask::defend_fort);
    }
    if (can_intercept && threat_target != kNoObject) {
      if (send_to_object(world, *commands, leader_id, "attack", threat_target)) {
        ++stats_[player].army_orders;
      }
    } else if (fits) {
      for (const ObjectId member_id : local_company) {
        const auto* member = world.find(member_id);
        if (member != nullptr && member->state.is_held() &&
            member->state.holder == threatened_fort->holder.object) continue;
        if (send_to_object(world, *commands, member_id, "enter", threatened_fort->anchor)) {
          ++stats_[player].army_orders;
        }
      }
    } else if (!leader->state.is_held()) {
      if (send_to_point(world, *commands, leader_id, "move", fort_position)) {
        ++stats_[player].army_orders;
      }
    }
    fort_defenders.push_back(leader_id);
  }
  // Re-read issued orders as each hero chooses. A later hero can reinforce
  // the first, or avoid duplicating a march to an undefended objective.
  struct CompanyView {
    ObjectId hero;
    Point at;
    int soldiers, ranged, food, pace;
  };
  std::vector<CompanyView> companies;
  if (strategic) {
    for (const auto id : leaders) {
      const auto* hero = world.find(id);
      const auto* party = heroes->hero(id);
      if (!hero || !party || party->army.empty()) continue;
      CompanyView info{id, unit_position(world, *hero), static_cast<int>(party->army.size()), 0, 0, 0};
      int capacity = 0;
      for (const auto member : party->army) {
        const auto* unit = world.find(member);
        if (!unit || unit->state.health <= 0) continue;
        info.ranged += combat->profile(unit->class_index).shoots;
        const auto* ration = feeder ? feeder->find(member) : nullptr;
        if (ration && ration->feeds) {
          info.food += ration->food;
          capacity += ration->max_food;
        }
        const auto* move = movement ? movement->find(member) : nullptr;
        if (move && move->speed > 0) {
          const int speed = std::max(1, move->speed * move->speed_factor / 100);
          info.pace = info.pace ? std::min(info.pace, speed) : speed;
        }
      }
      info.food = capacity ? 64 * info.food / capacity : 64;
      companies.push_back(info);
    }
  }
  for (const auto leader_id : leaders) {
    if (std::ranges::find(resupplying, leader_id) != resupplying.end()) continue;
    if (std::ranges::find(fort_defenders, leader_id) != fort_defenders.end() ||
        std::ranges::find(released_fort_defenders, leader_id) != released_fort_defenders.end()) continue;
    const auto* leader = world.find(leader_id);
    const auto* company = heroes->hero(leader_id);
    const auto* current_order = active_order(*commands, leader_id);
    if (leader == nullptr || company == nullptr || company_training(*leader, *company) ||
        (travelling(current_order) && (current_order == nullptr || current_order->name != kCampaignMarch))) continue;
    auto* env = environment == nullptr ? nullptr : &environment->env();
    const auto siege_scope = EnvScope::for_building(leader_id);
    if (env != nullptr && env->read_object(siege_scope, kNavalShip) != kNoObject) continue;
    const auto siege_gate = env == nullptr ? kNoObject :
        static_cast<ObjectId>(env->read_int(siege_scope, kSiegeGate));
    const auto* battle = active_order(*commands, leader_id);
    if (battle != nullptr && battle->verb == "retreat") continue;
    const auto* planned_gate = world.find(siege_gate);
    const auto* siege_town = planned_gate == nullptr ? nullptr :
        economy->settlements().for_object(planned_gate->settlement);
    const bool siege_planned = siege_town != nullptr && hostile(siege_town->owner) && alive_anchor(*siege_town);
    const bool finishing_siege = siege_planned &&
        (siege_town->is_outpost() ? (!occupied_outpost(world, *siege_town) &&
             economy->is_valid_capture_target(world, siege_town->id)) : breached(*planned_gate));
    // The hero's move script still owns the company's orders after the
    // route ends. Let it finish before handing the army over to capture.
    if (finishing_siege && battle != nullptr && battle->object == siege_gate &&
        (battle->name == kBreachApproach || battle->name == kBreachCrossing)) continue;
    const bool preparing_siege = siege_planned && !finishing_siege && company->army.size() >= 3;
    const auto centre = unit_position(world, *leader);
    const auto from_area = land_area(world, centre);
    if (from_area == kNoLsa) continue;
    const auto conquest_value = [&](const Settlement& objective, std::int64_t defender_power) {
      if (tactics == nullptr) return 1;
      const auto destination = world.resolve_position(objective.anchor);
      const bool marching = distance_squared(centre, destination) > kCompanyMarchThresholdSquared;
      auto observation = tactical_position(destination, centre, static_cast<int>(company->army.size()));
      observation.readiness = finishing_siege && siege_town == &objective ? 48 : 20;
      if (defender_power >= 0) {
        const auto force = assess_deployable_company(world, *combat, *heroes, *economy, env,
                                                     leader_id, *company, objective.anchor);
        observation.advantage = strength_advantage(force.power, defender_power);
      }
      const int rating = action_value(*tactics, marching ? ArmyAction::advance : ArmyAction::capture, observation);
      if (committed_siege && finishing_siege && siege_town == &objective) return std::max(1, rating);
      return rating;
    };
    const auto issue_conquest_order = [&](const Settlement& objective, std::int64_t defender_power = -1,
                                          bool campaign_approved = false) {
      // The strategic head already scored this plan, including the tactical
      // recommendation. A second context-free veto loses the supply decision.
      if (!campaign_approved && conquest_value(objective, defender_power) <= 0) return false;
      const auto destination = world.resolve_position(objective.anchor);
      const bool marching = distance_squared(centre, destination) > kCompanyMarchThresholdSquared;
      const bool must_damage = (objective.is_outpost() || objective.is_stronghold()) &&
                               !economy->is_valid_capture_target(world, objective.id);
      const auto verb = must_damage ? "attack" : "capture";
      const auto* order = active_order(*commands, leader_id);
      if (!marching && order != nullptr && order->verb == verb && order->object == objective.anchor) {
        return true;
      }
      const bool issued = marching ?
          send_to_point(world, *commands, leader_id, "advance", destination, objective.anchor,
                        kCampaignMarch) :
          send_to_object(world, *commands, leader_id, verb, objective.anchor);
      if (objective.is_outpost() && env != nullptr) {
        env->write_int(siege_scope, kCampaignOutpost, static_cast<std::int32_t>(objective.anchor));
      }
      if (issued) ++stats_[player].army_orders;
      return issued;
    };
    const Settlement* commanded_objective = battle == nullptr ? nullptr :
        economy->settlements().for_object(battle->object);
    const bool attacking_settlement_order = commanded_objective != nullptr &&
        hostile(commanded_objective->owner) &&
        alive_anchor(*commanded_objective) &&
        (battle->name == kCampaignMarch || battle->name == kSiegeApproach ||
         battle->verb == "attack" || battle->verb == "capture");
    const Settlement* active_assault = siege_planned ? siege_town :
        attacking_settlement_order ? commanded_objective : nullptr;
    if (active_assault != nullptr) {
      const auto point = world.resolve_position(active_assault->anchor);
      const bool bombarding = tactics != nullptr && siege_planned &&
                              occupied_outpost(world, *active_assault);
      const auto defenders = collect_army(world, *combat, active_assault->owner, point,
                                          policy.defend_radius, true, !bombarding);
      if (!score_for_objective(leader_id, *company, *active_assault, defenders.power).allowed) {
        if (env != nullptr && static_cast<ObjectId>(env->read_int(siege_scope, kSiegeEngine)) != kNoObject) {
          (void)service_siege(world, *commands, *economy, *heroes, *env, leader_id, /*recall=*/true);
        }
        const Settlement* local_target = nullptr;
        std::int64_t nearest = 1900LL * 1900 + 1;
        for (const Settlement& set : economy->settlements().all()) {
          if (!hostile(set.owner) || !alive_anchor(set) || !set.can_be_captured ||
              (!set.is_village() && !set.is_outpost())) continue;
          const Point position = world.resolve_position(set.anchor);
          const auto distance = distance_squared(centre, position);
          if (distance >= nearest || land_area(world, position) != from_area) continue;
          const auto guard = collect_army(world, *combat, set.owner, position,
                                          policy.defend_radius, true, !set.is_stronghold());
          if (!score_for_objective(leader_id, *company, set, guard.power).allowed) continue;
          local_target = &set;
          nearest = distance;
        }
        if (local_target != nullptr) {
          (void)issue_conquest_order(*local_target);
        } else {
          const Settlement* home = nullptr;
          std::int64_t home_distance = std::numeric_limits<std::int64_t>::max();
          for (const auto& set : economy->settlements().all()) {
            if (set.owner != player || !set.is_stronghold() || !alive_anchor(set)) continue;
            const Point position = world.resolve_position(set.anchor);
            if (land_area(world, position) != from_area) continue;
            const auto distance = distance_squared(centre, position);
            if (distance >= home_distance) continue;
            home = &set;
            home_distance = distance;
          }
          if (home != nullptr && !leader->state.is_held() &&
              send_to_object(world, *commands, leader_id, "enter", home->anchor)) {
            ++stats_[player].army_orders;
          } else if (send_to_point(world, *commands, leader_id, "move", centre)) {
            ++stats_[player].army_orders;
          }
        }
        continue;
      }
      if (battle != nullptr && battle->started && battle->verb == "capture" &&
          battle->object == active_assault->anchor && active_assault->is_stronghold() &&
          defenders.units.empty()) {
        for (const ObjectId id : company->army) {
          const auto* member = world.find(id);
          const auto* order = active_order(*commands, id);
          if (member == nullptr || member->state.owner != player || member->state.health <= 0 ||
              member->state.is_held() || member->state.flags.unspawned ||
              member->state.flags.commands_disabled ||
              (military != kNoClass && !world.class_is_a(id, military)) ||
              (!idle_or_default_move(order) && order->verb != "stand_position")) continue;
          // The stock capture script retries idle troops. Formation stragglers
          // can still be standing at their last station after the breach.
          if (send_to_object(world, *commands, id, "capture", active_assault->anchor)) {
            ++stats_[player].army_orders;
          }
        }
      }
    }
    const auto siege_policy = params(player);
    if (env != nullptr && service_siege(world, *commands, *economy, *heroes, *env,
                                        leader_id, false, &siege_policy)) continue;

    if (finishing_siege && siege_town->is_stronghold() && movement != nullptr && !leader->state.is_held() &&
        env->read_int(siege_scope, kBreachAttempt) != static_cast<std::int32_t>(siege_gate)) {
      world.gate_lines().refresh(world);
      const auto* line = world.gate_lines().find(siege_gate);
      const Point hall = world.resolve_position(siege_town->anchor);
      Point gate = planned_gate->state.position;
      Point inward{hall.x - gate.x, hall.y - gate.y};
      if (line != nullptr && line->has_axis) {
        const Point midpoint{(line->a.x + line->b.x) / 2, (line->a.y + line->b.y) / 2};
        const Point normal = set_length({line->a.y - line->b.y, line->b.x - line->a.x}, 1024);
        const Point bearing = set_length({hall.x - midpoint.x, hall.y - midpoint.y}, 1024);
        // Custom maps can place gate art sideways relative to the city.
        if (std::abs(1LL * normal.x * bearing.x + 1LL * normal.y * bearing.y) >= 400000) {
          gate = midpoint;
          inward = normal;
        }
      }
      const auto side = [&](Point p) {
        return 1LL * (p.x - gate.x) * inward.x + 1LL * (p.y - gate.y) * inward.y;
      };
      if (side(hall) < 0) inward = {-inward.x, -inward.y};
      if (side(hall) > 0 && side(centre) <= 0) {
        const auto& grid = movement->grid();
        bool routed = false;
        for (const int clearance : {180, 120, 64}) {
          const Point step = set_length(inward, clearance);
          const Point outside{gate.x - step.x, gate.y - step.y};
          Point inside{gate.x + step.x, gate.y + step.y};
          if (!grid.passable_3x3(outside) || !grid.passable_3x3(inside) ||
              !grid.line_is_clear(outside, inside)) continue;
          const bool at_entrance = distance_squared(centre, outside) <= 160LL * 160;
          const Point onward = set_length({hall.x - inside.x, hall.y - inside.y}, 330);
          const Point rally{inside.x + onward.x, inside.y + onward.y};
          if (grid.passable_3x3(rally) && side(rally) > 0) inside = rally;
          // The live objective and deployable strength were checked above.
          // Crossing the breach completes the approved siege order.
          if (send_to_point(world, *commands, leader_id, "move", at_entrance ? inside : outside,
                            siege_gate, at_entrance ? kBreachCrossing : kBreachApproach)) {
            if (at_entrance) env->write_int(siege_scope, kBreachAttempt, static_cast<std::int32_t>(siege_gate));
            ++stats_[player].army_orders;
          }
          routed = true;
          break;
        }
        if (routed) continue;
      }
    }
    const ObjectId staged_anchor = env == nullptr ? kNoObject :
        static_cast<ObjectId>(env->read_int(siege_scope, kCampaignOutpost));
    const Settlement* staged_outpost = economy->settlements().for_object(staged_anchor);
    if (staged_outpost != nullptr && (!staged_outpost->is_outpost() || !alive_anchor(*staged_outpost) ||
        (staged_outpost->owner != player && !hostile(staged_outpost->owner)))) {
      env->write_int(siege_scope, kCampaignOutpost, 0);
      staged_outpost = nullptr;
    }
    if (staged_outpost != nullptr && staged_outpost->owner == player) {
      bool assembling_at_fort = false;
      const auto enter_fort = [&](ObjectId unit_id) {
        const auto* unit = world.find(unit_id);
        if (unit == nullptr || unit->state.health <= 0 ||
            (unit->state.is_held() && unit->state.holder == staged_outpost->holder.object)) return;
        const auto* fighter = combat->find(unit_id);
        const auto* enemy = fighter == nullptr ? nullptr : world.find(fighter->target);
        if (enemy != nullptr && enemy->state.health > 0 && !enemy->state.is_held() &&
            hostile(enemy->state.owner) &&
            distance_squared(unit_position(world, *unit), unit_position(world, *enemy)) <= 700LL * 700) {
          assembling_at_fort = true;
          return;
        }
        if (send_to_object(world, *commands, unit_id, "enter", staged_outpost->anchor)) {
          ++stats_[player].army_orders;
        }
        assembling_at_fort = true;
      };
      enter_fort(leader_id);
      for (const ObjectId member : company->army) enter_fort(member);
      if (assembling_at_fort) continue;
    }

    if (battle != nullptr && battle->name == kCampaignMarch) {
      const auto* objective = economy->settlements().for_object(battle->object);
      if (objective != nullptr && hostile(objective->owner) && alive_anchor(*objective) &&
          (objective->is_shipyard() || objective->can_be_captured)) {
        const bool close = distance_squared(centre, world.resolve_position(objective->anchor)) <=
                           kCompanyMarchThresholdSquared;
        if (!objective->is_stronghold() && !(tactics != nullptr && occupied_outpost(world, *objective))) {
          if (close && (objective->is_village() || objective->is_outpost())) {
            (void)issue_conquest_order(*objective, -1, strategic);
          }
          continue;
        }
        const Settlement* local_target = nullptr;
        std::int64_t nearest = 1900LL * 1900 + 1;
        for (const Settlement& set : economy->settlements().all()) {
          if (!hostile(set.owner) || !alive_anchor(set) || !set.can_be_captured ||
              (!set.is_village() && !set.is_outpost())) continue;
          const Point point = world.resolve_position(set.anchor);
          const auto distance = distance_squared(centre, point);
          if (distance >= nearest || land_area(world, point) != from_area) continue;
          const auto guard = collect_army(world, *combat, set.owner, point,
                                          policy.defend_radius, true, !set.is_stronghold());
          if (!score_for_objective(leader_id, *company, set, guard.power).allowed) continue;
          local_target = &set;
          nearest = distance;
        }
        if (local_target != nullptr && !(tactics != nullptr && occupied_outpost(world, *local_target)) &&
            issue_conquest_order(*local_target)) continue;
        if (!close && (!battle->started || marching_company(leader_id))) continue;
      }
    }

    // Cities need a full-sized company even when they are open or lightly guarded.
    if (!leader->state.is_held() && company->army.size() >= 3) {
      const Settlement* objective = nullptr;
      std::int64_t objective_defenders = 0;
      std::tuple<bool, std::int64_t, std::int64_t> best_city_score{};
      constexpr std::int64_t city_range = 1000LL * 1000 + 1;
      for (const auto& town : economy->settlements().all()) {
        if (!town.is_stronghold() || !hostile(town.owner) || !alive_anchor(town) ||
            !economy->is_valid_capture_target(world, town.id)) continue;
        const auto position = world.resolve_position(town.anchor);
        const auto distance = distance_squared(centre, position);
        if (distance >= city_range || land_area(world, position) != from_area) continue;
        const auto* hall = world.find(town.anchor);
        const auto radius = combat->profile(hall->class_index).radius;
        const Point direction{centre.x - position.x, centre.y - position.y};
        const Point offset = set_length(direction, radius + 65);
        const Point approach{position.x + offset.x, position.y + offset.y};
        const bool clear_approach = movement != nullptr && movement->grid().line_is_clear(centre, approach);
        const bool breached_siege = finishing_siege && siege_town == &town;
        if (distance > 380LL * 380 && movement != nullptr && !clear_approach && !breached_siege) continue;
        const bool closed_gate = std::ranges::any_of(world.objects(), [&](const auto& building) {
          return building.settlement == town.object && building.object != nullptr &&
                 building.object->is_a(NativeClass::gate) && !breached(building);
        });
        if (closed_gate && !breached_siege) {
          if (!clear_approach) continue;
          // Another entrance can still be sealed when the company is already
          // inside. Only gates on its direct approach to the hall matter here.
          world.gate_lines().refresh(world);
          std::vector<GateCrossing> crossings;
          const Point route[]{centre, approach};
          world.gate_lines().crossings(route, crossings);
          if (std::ranges::any_of(crossings, [&](const GateCrossing& crossing) {
                const auto* gate = world.find(crossing.gate);
                return gate != nullptr && hostile(gate->state.owner) && !breached(*gate);
              })) continue;
        }
        const auto defenders = collect_army(world, *combat, town.owner, position, 1000, true);
        if (!score_for_objective(leader_id, *company, town, defenders.power).allowed) continue;
        if (tactics == nullptr &&
            (defenders.units.size() > 5 || defenders.units.size() >= company->army.size())) continue;
        const auto tactical = conquest_value(town, defenders.power);
        if (tactical <= 0) continue;
        const auto city_score = std::tuple{tactics == nullptr && town.owner == campaign_rival,
            20 * tactical - (rival_danger[town.owner] + defenders.power), -distance};
        if (objective != nullptr && city_score <= best_city_score) continue;
        objective = &town;
        objective_defenders = defenders.power;
        best_city_score = city_score;
      }
      if (objective != nullptr && issue_conquest_order(*objective, objective_defenders)) {
        if (campaign_rival != objective->owner) {
          campaign_rival = objective->owner;
          if (environment != nullptr) {
            environment->env().write_int(scope, rival_key, campaign_rival + 1);
          }
        }
        continue;
      }
    }

    if (battle != nullptr && (battle->verb == "engage" ||
        (battle->name == kFieldEngagement && world.state(battle->object) != nullptr &&
         world.state(battle->object)->health > 0 &&
         distance_squared(leader->state.position, world.resolve_position(battle->object)) <= 1500LL * 1500))) continue;
    const auto* captain = combat->find(leader_id);
    std::int64_t power = captain == nullptr ? 0 : strength(*combat, *captain);
    for (const auto id : company->army) {
      const auto* soldier = combat->find(id);
      if (soldier != nullptr && soldier->alive) power += strength(*combat, *soldier);
    }

    const ObjectId threat = open_field_target(centre, from_area);
    const auto threat_point = world.resolve_position(threat);
    const auto defense = static_cast<std::int64_t>(policy.defend_radius) * policy.defend_radius;
    const Settlement* home = nullptr;
    std::int64_t home_distance = std::numeric_limits<std::int64_t>::max();
    for (const auto& set : economy->settlements().all()) {
      if (set.owner != player || !set.is_stronghold() || !alive_anchor(set)) continue;
      const auto point = world.resolve_position(set.anchor);
      if (land_area(world, point) != from_area) continue;
      const auto distance = distance_squared(centre, point);
      if (distance < home_distance) {
        home = &set;
        home_distance = distance;
      }
    }
    const auto capacity = std::max(1, heroes->max_army(world, leader_id));
    const auto launch_size = std::min(capacity, policy.attack_army_size);
    const bool campaigning = campaign_rival != kNoPlayer && !leader->state.is_held() &&
                             home_distance > 1800LL * 1800;
    const auto minimum = campaigning ? std::max(1, launch_size / 2) :
        army.units.size() >= kMilitaryLimit - 10 ? std::min(launch_size, 40) : launch_size;
    const bool strong_enough = company->army.size() >= static_cast<std::size_t>(minimum);

    const bool forecast = tactics && weights[kNeuralActionWeights] != 0;
    std::vector<int> reserves;
    int pace = 0;
    int food_seconds = 0;
    int refill = 0;
    const Settlement* forward_depot = nullptr;
    std::int64_t depot_range = std::numeric_limits<std::int64_t>::max();
    bool needs_rest = false;
    if (feeder != nullptr) {
      std::int32_t low_food = 0;
      std::int32_t seriously_wounded = 0;
      std::int32_t fed_units = 0;
      const auto assess = [&](ObjectId id) {
        const auto* unit = world.find(id);
        const auto* ration = feeder->find(id);
        if (unit == nullptr || unit->state.health <= 0 || ration == nullptr || !ration->feeds ||
            ration->max_food <= 0) return;
        const auto* garrison = economy->settlements().for_object(unit->state.holder);
        if (garrison != nullptr && garrison->holder.object == unit->state.holder &&
            garrison->owner == player && (garrison->is_stronghold() || garrison == staged_outpost) &&
            ration->food < ration->max_food) {
          const auto served = economy->withdraw(garrison->id, Resource::food, ration->max_food - ration->food);
          if (served > 0) (void)feeder->set_food(id, ration->food + served);
        }
        if (forecast && feeder->rules().drop_food_by_one_interval > 0) {
          reserves.push_back(ration->food);
          refill += std::max(0, ration->max_food - ration->food);
          const auto* move = movement ? movement->find(id) : nullptr;
          if (move && move->speed > 0) {
            const int speed = std::max(1, move->speed * move->speed_factor / 100);
            pace = pace ? std::min(pace, speed) : speed;
          }
        }
        ++fed_units;
        if (ration->food * 4 <= ration->max_food) ++low_food;
        if (const auto maximum = combat->max_health(id); maximum > 0 &&
            static_cast<std::int64_t>(unit->state.health) * 2 < maximum) ++seriously_wounded;
      };
      assess(leader_id);
      for (const auto id : company->army) assess(id);

      if (!reserves.empty()) {
        // Use the lowest quartile rather than one straggler or the hero.
        const auto quartile = reserves.begin() + reserves.size() / 4;
        std::nth_element(reserves.begin(), quartile, reserves.end());
        food_seconds = static_cast<int>(static_cast<std::int64_t>(*quartile) *
                                       feeder->rules().drop_food_by_one_interval / 1000);
        if (pace == 0) pace = 50;
        for (const auto& depot : economy->settlements().all()) {
          if (depot.owner != player || (!depot.is_stronghold() && &depot != staged_outpost) ||
              !alive_anchor(depot) || depot.food() < std::max(20, refill)) continue;
          const Point at = world.resolve_position(depot.anchor);
          const auto range = isqrt(distance_squared(centre, at));
          if (land_area(world, at) == from_area && range < depot_range) {
            depot_range = range;
            forward_depot = &depot;
          }
        }
      }
      needs_rest = fed_units > 0 && (low_food * 3 >= fed_units || seriously_wounded * 3 >= fed_units);
      if (needs_rest) {
        const Settlement* depot = nullptr;
        std::int64_t depot_distance = std::numeric_limits<std::int64_t>::max();
        for (const auto& set : economy->settlements().all()) {
          if (set.owner != player || (!set.is_stronghold() && &set != staged_outpost) ||
              !alive_anchor(set)) continue;
          const bool inside = leader->state.holder == set.holder.object;
          if (set.food() < std::max(20, fed_units * 4) && !(inside && low_food == 0)) continue;
          const Point where = world.resolve_position(set.anchor);
          if (land_area(world, where) != from_area) continue;
          const auto distance = distance_squared(centre, where);
          const auto score = rank_spatially ?
              isqrt(distance) - 16 * spatial_value(set, centre, static_cast<int>(company->army.size()),
                                                   kNoObject, false, ObjectiveUse::resupply) : distance;
          if (score >= depot_distance) continue;
          depot = &set;
          depot_distance = score;
        }
        if (depot != nullptr) {
          if (leader->state.holder != depot->holder.object &&
              send_to_object(world, *commands, leader_id, "enter", depot->anchor)) ++stats_[player].army_orders;
          continue;
        }
      }
    }

    if (staged_outpost != nullptr && staged_outpost->owner == player &&
        leader->state.holder == staged_outpost->holder.object) {
      if (needs_rest) continue;
      std::vector<ObjectId> reserve(company->army.begin(), company->army.end());
      std::stable_sort(reserve.begin(), reserve.end(), [&](ObjectId a, ObjectId b) {
        const auto* left = world.find(a);
        const auto* right = world.find(b);
        const auto left_max = combat->max_health(a);
        const auto right_max = combat->max_health(b);
        const std::int64_t left_health = left == nullptr || left_max <= 0 ? 0 :
            static_cast<std::int64_t>(left->state.health) * 100 / left_max;
        const std::int64_t right_health = right == nullptr || right_max <= 0 ? 0 :
            static_cast<std::int64_t>(right->state.health) * 100 / right_max;
        return left_health > right_health;
      });
      const std::size_t reserve_count = reserve.empty() ? 0 :
          std::max<std::size_t>(1, reserve.size() / 4);
      for (std::size_t i = 0; i < reserve_count; ++i) {
        const ObjectId unit = reserve[i];
        const auto* member = world.find(unit);
        if (member == nullptr || member->state.holder != staged_outpost->holder.object ||
            !heroes->detach(world, unit)) continue;
        if (env != nullptr) {
          env->write_int(EnvScope::for_building(unit), kOutpostReserve,
                         static_cast<std::int32_t>(staged_outpost->anchor));
        }
      }
      if (env != nullptr) env->write_int(siege_scope, kCampaignOutpost, 0);
      continue;
    }

    if (home != nullptr && home_distance <= 4 * defense) {
      const auto home_point = world.resolve_position(home->anchor);
      const auto intruder = open_field_target(home_point, from_area);
      const auto* enemy = world.find(intruder);
      if (enemy != nullptr && distance_squared(home_point, enemy->state.position) <= defense &&
          distance_squared(centre, enemy->state.position) <= 4 * defense) {
        const auto enemy_power = collect_army(world, *combat, enemy->state.owner,
                                              enemy->state.position, policy.defend_radius,
                                              true, false).power;
        const auto* env = environment == nullptr ? nullptr : &environment->env();
        const auto force = assess_deployable_company(world, *combat, *heroes, *economy, env,
                                                     leader_id, *company, kNoObject);
        if (force.soldiers >= 3 && reforged_action_score(force.soldiers, force.power,
              enemy_power, 3, policy.attack_strength_percent).allowed) {
          if (send_to_object(world, *commands, leader_id, "attack", intruder)) {
            ++stats_[player].army_orders;
            ++stats_[player].enemy_targets;
          }
          continue;
        }
      }
    }

    if (threat != kNoObject && home != nullptr && distance_squared(centre, threat_point) <= defense) {
      const auto* enemy = world.find(threat);
      const auto enemy_power = collect_army(world, *combat, enemy->state.owner, threat_point,
                                            policy.defend_radius, true).power;
      if (power * 100 < enemy_power * policy.retreat_strength_percent) {
        if (send_to_object(world, *commands, leader_id, "enter", home->anchor)) ++stats_[player].army_orders;
        continue;
      }
    }

    const bool local_siege = company->army.size() >= 10;
    const bool early_offensive = company->army.size() >=
        static_cast<std::size_t>(std::clamp(launch_size / 3, 10, 20));
    if (!strong_enough && !local_siege && !finishing_siege && !preparing_siege) {
      if (home != nullptr && !leader->state.is_held() &&
          send_to_object(world, *commands, leader_id, "enter", home->anchor)) ++stats_[player].army_orders;
      continue;
    }
    // A separate choice for each available company. Preserve committed
    // sieges, scripted emergency recovery and the normal route checks.
    constexpr auto objective_key = "PPO objective";
    constexpr auto until_key = "PPO objective until";
    constexpr auto intent_key = "PPO objective intent";
    ObjectId committed = kNoObject;
    int mission = 0;
    bool sampled = false;
    if (rank_spatially && view.observation.back() && !finishing_siege && !preparing_siege &&
        !company->army.empty()) {
      auto state = view.observation;
      const int cell = sector(centre, world);
      state[240] = (cell % 4) * 20;
      state[241] = (cell / 4) * 20;
      state[242] = std::min(64, static_cast<int>(company->army.size()));
      state[243] = std::min<std::int64_t>(64, power / 100);
      state[244] = reserves.empty() ? 64 : std::clamp(food_seconds / 10, 0, 64);
      state[245] = home ? std::min<std::int64_t>(64, isqrt(home_distance) / 200) : 64;
      state[246] = threat == kNoObject ? 64 :
          std::min<std::int64_t>(64, isqrt(distance_squared(centre, threat_point)) / 100);
      state[247] = !home ? -64 : leader->state.holder == home->holder.object ? 64 : 0;
      state[248] = strong_enough ? 64 : 0;
      state[249] = view.intent * 5;
      if (env && env->read_int(siege_scope, until_key) > now) {
        const auto saved = env->read_object(siege_scope, objective_key);
        const auto* objective = economy->settlements().for_object(saved);
        if (objective && hostile(objective->owner) && alive_anchor(*objective) &&
            (objective->can_be_captured || objective->is_shipyard())) committed = objective->anchor;
      }
      sampled = committed == kNoObject;
      if (!sampled) mission = env->read_int(siege_scope, intent_key);
      else {
        const auto scores = policy_scores(actor, state, true);
        mission = static_cast<int>(std::max_element(scores.begin(), scores.begin()+6) - scores.begin());
      }
      if (mission == 4 && home) {
        if (leader->state.holder != home->holder.object &&
            send_to_object(world, *commands, leader_id, "enter", home->anchor))
          ++stats_[player].army_orders;
        continue;
      }
    }
    const Settlement* target = nullptr;
    std::tuple<bool, bool, bool, int, std::int64_t, std::int64_t> best_score{};
    int best_march = 0;
    const auto landed_target = env == nullptr ? kNoObject : env->read_object(siege_scope, kNavalTarget);
    ObjectId entrance = kNoObject;
    LsaId target_area = kNoLsa;
    for (const auto& set : economy->settlements().all()) {
      if (!hostile(set.owner) || !alive_anchor(set) ||
          (!set.is_stronghold() && !set.is_outpost() && !set.is_teuton_tent() && !set.is_village() && !set.is_shipyard())) continue;
      if ((set.is_stronghold() || set.is_outpost() || set.is_teuton_tent() || set.is_village()) && !set.can_be_captured) continue;
      if (set.is_stronghold() && !set.can_be_attacked &&
          !economy->is_valid_capture_target(world, set.id)) continue;
      const auto point = world.resolve_position(set.anchor);
      const auto area = land_area(world, point);
      if (area == kNoLsa) continue;
      const bool siege_objective = (finishing_siege || preparing_siege) && siege_town == &set;
      const auto distance = distance_squared(centre, point);
      const auto cave = find_tunnel(from_area, area);
      const bool overseas = area != from_area && cave == kNoObject;
      const bool nearby = area == from_area && distance <= 1900LL * 1900;
      const bool exposed_approach = early_offensive && distance <= 14000LL * 14000 &&
                                    (!overseas || company->army.size() >= 20);
      const bool local_conquest = nearby && (set.is_village() || set.is_outpost());
      if (!strong_enough && !siege_objective &&
          !(rank_spatially && local_conquest) &&
          (!set.is_stronghold() || (!nearby && !exposed_approach))) continue;
      if (overseas && std::ranges::none_of(transport_seas, [&](LsaId sea) {
            return sea_connects(world.lsa(), sea, from_area, area);
          })) continue;
      const auto guard = collect_army(world, *combat, set.owner, point,
                                      policy.defend_radius, true);
      // Artillery can force a larger garrison out. Check the defenders who
      // could reach the builders before ruling out this approach.
      const bool fort_siege = tactics != nullptr && set.can_be_attacked && local_siege &&
                              occupied_outpost(world, set);
      const auto immediate_guard = fort_siege ?
          collect_army(world, *combat, set.owner, point, policy.defend_radius, true, false).power :
          guard.power;
      if (!score_for_objective(leader_id, *company, set, immediate_guard).allowed) continue;
      if (!strong_enough && !siege_objective && !nearby && guard.units.size() > 5) continue;
      const auto cost = distance + (overseas ? 4000000LL : 0);
      const auto strategic_priority = (set.is_stronghold() ? -rival_danger[set.owner] : rival_danger[set.owner]) -
                                      isqrt(cost) / 4 - guard.power / 3;
      const bool campaign_city = set.is_stronghold() && set.owner == campaign_rival;
      // The network ranks admissible targets. A siege already in progress
      // keeps priority, and the same scripted orders carry out the choice.
      int tactical = 0;
      if (tactics != nullptr) {
        auto observation = tactical_position(point, centre, static_cast<int>(company->army.size()));
        observation.advantage = strength_advantage(power, immediate_guard);
        observation.readiness = siege_objective ? 48 : 24;
        observation.demand = overseas ? -48 : 0;
        const bool needs_engine = fort_siege || (set.is_stronghold() && intact_gates[set.object] > 0);
        tactical = action_value(*tactics, needs_engine ? ArmyAction::siege : ArmyAction::advance, observation);
        if (!strategic && tactical <= 0) continue;
      }
      // Estimate a round trip without doing a path search per target.
      // Existing tunnel, embarkation and siege scripts execute the order.
      const auto spatial = spatial_value(set, centre, static_cast<int>(company->army.size()),
                                         cave, overseas, ObjectiveUse::assault);
      int march = 0;
      const int travel = static_cast<int>(isqrt(distance) * 5 / (4 * (pace ? pace : 50))) +
                         (overseas ? 60 : cave != kNoObject ? 15 : 0);
      const int siege = intact_gates[set.object] > 0 ? 60 : fort_siege ? 30 : 0;
      const auto support = observation_cache.find(set.anchor);
      const bool stocked = support != observation_cache.end() && support->second[24] <= 12;
      const int back = stocked ? 15 : travel;
      if (!reserves.empty() && !siege_objective)
        march = neural_march(weights, {food_seconds, travel, siege, back, set.is_village(), stocked});

      int campaign = 0;
      if (strategic) {
        CampaignInputs x{};
        std::copy_n(view.output.begin() + 10, 16, x.begin());
        std::copy_n(view.map.begin() + 32 + 8 * sector(point, world), 8, x.begin() + 16);
        std::ranges::copy(view.rivals[set.owner], x.begin() + 24);
        x[32] = set.is_stronghold() ? 48 : 0;
        x[33] = set.is_village() ? 48 : 0;
        x[34] = (set.is_outpost() || set.is_teuton_tent()) ? 48 : 0;
        x[35] = visible(point) ? strength_advantage(power, immediate_guard) : 0;
        x[36] = static_cast<int>(company->army.size());
        x[37] = travel / 10;
        x[38] = siege;
        x[39] = reserves.empty() ? 0 : (food_seconds - travel - siege - back) / 5;
        x[40] = stocked ? 48 : 0;
        x[41] = overseas ? 48 : 0;
        x[42] = cave != kNoObject ? 48 : 0;
        x[43] = view.map[9];
        x[44] = view.map[27]; // net food change over two minutes
        x[45] = visible(point) ? set.food() / 40 : 0;
        x[46] = visible(point) ? static_cast<int>(guard.units.size()) : 0;
        x[47] = tactical;
        x[48] = static_cast<int>(spatial);
        x[49] = march;
        x[50] = static_cast<int>(companies.size()) * 6;
        x[51] = 64; // fastest same-land reinforcement, in 10-second steps
        for (const auto& other : companies) {
          if (other.hero == leader_id) {
            x[52] = reserves.empty() ? other.food : food_seconds / 5;
            x[53] = 64 * other.ranged / other.soldiers;
            continue;
          }
          const auto* order = active_order(*commands, other.hero);
          const bool assigned = order && (order->object == set.anchor ||
              (order->name == kCampaignMarch && distance_squared(order->point, point) < 1000LL * 1000));
          if (assigned) x[54] += other.soldiers;
          if (land_area(world, other.at) != area) continue;
          const int eta = static_cast<int>(isqrt(distance_squared(other.at, point)) * 5 /
                                          (4 * (other.pace ? other.pace : 50)));
          if (eta < x[51] * 10) {
            x[51] = eta / 10;
            x[55] = other.soldiers;
            x[56] = other.food;
            x[57] = 64 * other.ranged / other.soldiers;
          }
          if (eta <= travel + 30 && (assigned || !travelling(order))) x[58] += other.soldiers;
        }
        x[59] = home ? static_cast<int>(isqrt(home_distance) / 300) : 64;
        x[60] = siege_objective ? 48 : 0;
        x[61] = view.map[10];
        x[62] = x[33] && !reserves.empty() ? std::clamp((180 - food_seconds) / 3, 0, 60) : 0;
        x[63] = set.is_village() ? x[54] : 0;
        campaign = neural_campaign(weights, x);
        if ((mission == 1 && set.is_village()) || (mission == 2 && set.is_outpost()) ||
            (mission == 3 && set.is_stronghold())) campaign += 128;
        if (mission == 5) campaign += 96 - std::min<int>(192, isqrt(distance) / 50);
        if (view.intent == 1 && set.is_village()) campaign += 56;
        if (view.intent == 9 && set.is_outpost()) campaign += 56;
        if (view.intent == 10 && set.is_stronghold()) campaign += 64;
        if (view.intent == 11 && view.map[10] > 8 && !set.is_village()) campaign -= 60;
        // Compare the combined plan with holding only after seeing supplies,
        // objective type and other companies. Never strand an active siege.
        if (!siege_objective && tactical + campaign + march + spatial < -48) continue;
      }
      const auto priority = strategic_priority + 16 * march + 20 * tactical + 32 * campaign +
          (rank_spatially ? (set.is_stronghold() ? 160 : 0) + (campaign_city ? 90 : 0) +
                            16 * spatial : 0);
      const auto score = std::tuple{siege_objective, set.anchor == landed_target && !overseas,
                                   rank_spatially ? set.anchor == committed : campaign_city,
                                   rank_spatially ? 0 : set.is_stronghold() ? 2 : local_conquest ? 1 : 0,
                                   priority, -cost};
      if (target != nullptr && score <= best_score) continue;
      best_score = score;
      best_march = march;
      target = &set;
      target_area = area;
      entrance = cave;
    }
    if (landed_target != kNoObject) (void)env->erase(siege_scope, kNavalTarget);
    if (committed != kNoObject && (!target || target->anchor != committed))
      env->write_int(siege_scope, until_key, 0);
    if (target == nullptr) {
      if (!strong_enough && home != nullptr && !leader->state.is_held()) {
        if (send_to_object(world, *commands, leader_id, "enter", home->anchor)) ++stats_[player].army_orders;
        continue;
      }
      if (threat != kNoObject && distance_squared(centre, threat_point) <= defense &&
          send_to_point(world, *commands, leader_id, "advance", threat_point)) ++stats_[player].army_orders;
      continue;
    }
    // Compare a refill against the chosen march. A full army cannot get
    // trapped waiting for more food, nor do we interrupt a committed siege.
    if (forward_depot && refill >= static_cast<int>(reserves.size()) * 3 &&
        leader->state.holder != forward_depot->holder.object && !finishing_siege && !preparing_siege &&
        best_march < 0 && threat == kNoObject) {
      const int travel = static_cast<int>(depot_range * 5 / (4 * pace));
      if (neural_march(weights, {food_seconds, travel, 0, 0, false, true}) > best_march + 16 &&
          send_to_object(world, *commands, leader_id, "enter", forward_depot->anchor)) {
        ++stats_[player].army_orders;
        continue;
      }
    }
    if (sampled) {
      if (env) {
        env->write_object(siege_scope, objective_key, target->object);
        env->write_int(siege_scope, intent_key, mission);
        env->write_int(siege_scope, until_key, static_cast<int>(now + 60000));
      }
    }
    if (target->is_stronghold() && campaign_rival != target->owner) {
      campaign_rival = target->owner;
      if (environment != nullptr) environment->env().write_int(scope, rival_key, campaign_rival + 1);
    }
    ++stats_[player].enemy_targets;
    const auto target_id = target->anchor;
    const auto destination = world.resolve_position(target_id);
    if (entrance != kNoObject) {
      if (send_to_object(world, *commands, leader_id, "teleport", entrance)) ++stats_[player].army_orders;
      continue;
    }
    if (target_area != from_area) {
      if (request_transport(world, *economy, *commands, *command_bar_, *company, leader_id,
                            player, from_area, target_area, *target, policy.gold_reserve)) {
        ++stats_[player].army_orders;
      }
      continue;
    }

    // Approach a defended city from outside tower range and use the stock
    // construction/attack orders. Never march an army through a closed gate.
    ObjectId gate = finishing_siege && siege_town == target ? siege_gate : kNoObject;
    SiegePositions sites;
    const bool bombard_fort = tactics != nullptr && target->can_be_attacked && occupied_outpost(world, *target);
    if (gate == kNoObject && (target->is_stronghold() || bombard_fort)) {
      const auto* graph = world.class_graph();
      // At dispatch the nearest builders choose the engine's nation. Plan
      // within the range shared by the engines those builders can produce.
      CombatProfile engine;
      bool found_engine = false;
      if (graph != nullptr) {
        for (const auto member : company->army) {
          const auto* unit = world.find(member);
          if (unit == nullptr || unit->state.health <= 0 || is_mage(world, unit->class_index)) continue;
          const auto race = race_from_name(graph->property(unit->class_index, "race"));
          const auto catapult = graph->lookup(catapult_class_for_race(race));
          if (catapult == kNoClass) continue;
          const auto profile = combat->profile(catapult);
          if (!found_engine) engine = profile;
          engine.range = std::min(engine.range, profile.range);
          engine.min_range = std::max(engine.min_range, profile.min_range);
          found_engine = true;
        }
      }
      std::int64_t best_gate = std::numeric_limits<std::int64_t>::min();
      bool has_gate = false;
      Point immediate_threat = kHeldPosition;
      std::int64_t threat_distance = std::numeric_limits<std::int64_t>::max();
      for (const auto& building : world.objects()) {
        if (building.settlement != target->object || building.object == nullptr ||
            !(bombard_fort ? building.id == target->anchor : building.object->is_a(NativeClass::gate))) continue;
        has_gate = true;
        if (breached(building)) {
          gate = building.id;
          break;
        }
        const auto point = building.state.position;
        const auto distance = distance_squared(centre, point);
        if (tactics == nullptr && -distance <= best_gate) continue;
        const auto towers = siege_towers(world, *combat, *economy, player, point);
        for (const auto& tower : towers) {
          const auto range = tower.reach + 120;
          const auto distance_to_tower = distance_squared(centre, tower.position);
          if (distance_to_tower <= 1LL * range * range && distance_to_tower < threat_distance) {
            immediate_threat = tower.position;
            threat_distance = distance_to_tower;
          }
        }
        if (!found_engine) continue;
        const auto approach = battle != nullptr && battle->name == kSiegeApproach &&
                              battle->object == building.id ? battle->point : centre;
        // The policy chooses the objective, never the individual gun site.
        const auto plan = siege_positions(world, engine, point, destination, approach, from_area, towers);
        if (plan.army == kHeldPosition) continue;
        const std::int64_t score = -distance;
        if (score <= best_gate) continue;
        best_gate = score;
        gate = building.id;
        sites = plan;
      }
      if (gate == kNoObject && has_gate) {
        if (immediate_threat != kHeldPosition && !leader->state.is_held()) {
          const auto rally = retreat_point(world, economy, *leader, immediate_threat);
          if (rally != kHeldPosition && send_to_point(world, *commands, leader_id, "retreat", rally)) {
            ++stats_[player].army_orders;
          }
        }
        continue;
      }
    }
    const auto* nearest_gate = world.find(gate);
    if (nearest_gate != nullptr && (bombard_fort || !breached(*nearest_gate))) {
      const auto staging = sites.army;
      if (env != nullptr) env->write_int(siege_scope, kSiegeGate, static_cast<std::int32_t>(gate));
      if (leader->state.is_held() || distance_squared(centre, staging) > 125LL * 125) {
        if (send_to_point(world, *commands, leader_id, "move", staging, gate, kSiegeApproach)) {
          ++stats_[player].army_orders;
        }
        continue;
      }
      // The move script orders the army to stand after its last path ends.
      // Wait for the command itself to finish so it cannot overwrite the build.
      if (battle != nullptr && battle->name == kSiegeApproach) continue;
      const auto gun = sites.engine;
      const auto crew_limit = std::min<std::size_t>(
          std::max(0, combat->constants().catapult_max_units),
          company->army.size());
      std::vector<ObjectId> crew;
      for (const auto member : company->army) {
        const auto* unit = world.find(member);
        if (unit != nullptr && !unit->state.is_held() && unit->state.health > 0 &&
            !is_mage(world, unit->class_index) && distance_squared(unit->state.position, staging) <= 380LL * 380) {
          crew.push_back(member);
        }
      }
      std::stable_sort(crew.begin(), crew.end(), [&](ObjectId a, ObjectId b) {
        return distance_squared(world.resolve_position(a), gun) <
               distance_squared(world.resolve_position(b), gun);
      });
      if (crew.size() > crew_limit) crew.resize(crew_limit);
      if (env != nullptr && crew.size() >= 3 &&
          command_bar_->aim(player, "build_catapult", crew, {gun, kNoObject}, {})) {
        for (const auto member : crew) {
          const auto* order = active_order(*commands, member);
          if (order == nullptr || order->verb != "build_catapult") continue;
          env->write_int(siege_scope, kSiegeEngine, static_cast<std::int32_t>(order->object));
          env->write_int(siege_scope, kSiegeGate, static_cast<std::int32_t>(gate));
          ++stats_[player].army_orders;
          break;
        }
      }
      continue;
    }

    if (target->is_village() || target->is_outpost() || target->is_teuton_tent() || target->is_stronghold()) {
      (void)issue_conquest_order(*target, -1, strategic);
    } else if (send_to_point(world, *commands, leader_id, "advance", destination, target_id, kCampaignMarch)) {
      ++stats_[player].army_orders;
    }
  }
}

}  // namespace imperivm::core::sim
