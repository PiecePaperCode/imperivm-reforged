#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "builder.hpp"
#include "imperivm/core/game/class_graph.hpp"
#include "imperivm/core/formats/grid.hpp"
#include "imperivm/core/script/host.hpp"
#include "imperivm/core/sim/ai.hpp"
#include "imperivm/core/sim/cmdbar.hpp"
#include "imperivm/core/sim/combat.hpp"
#include "imperivm/core/sim/command.hpp"
#include "imperivm/core/sim/economy.hpp"
#include "imperivm/core/sim/env.hpp"
#include "imperivm/core/sim/feeder.hpp"
#include "imperivm/core/sim/hero.hpp"
#include "imperivm/core/sim/host_setup.hpp"
#include "imperivm/core/sim/movement.hpp"
#include "imperivm/core/sim/reforged_ai.hpp"
#include "imperivm/core/sim/session.hpp"
#include "test.hpp"

using namespace imperivm::core::sim;
namespace script = imperivm::core::script;
using imperivm::core::ClassGraph;

namespace {

std::span<const std::byte> bytes_of(std::string_view text) noexcept {
  return std::span<const std::byte>(reinterpret_cast<const std::byte*>(text.data()), text.size());
}

class Scripts final : public ScriptResolver {
 public:
  std::span<const std::byte> source(std::string_view path) override {
    if (path == "follow.vs") return bytes_of("//void, Obj This, Obj leader\nSleep(100000);\n");
    if (path == "idle.vs") return bytes_of(idle_);
    if (path == "train.vs") return bytes_of(train_);
    if (path == "attack.vs") return bytes_of(attack_);
    if (path == "advance.vs") return bytes_of(advance_);
    if (path == "data/pathfinderinit.vs" && pathfinder_enabled_) return bytes_of(pathfinder_init_);
    if (path == "DATA/AI/Main.vs") return bytes_of(ai_);
    return {};
  }

  void enable_pathfinder() noexcept { pathfinder_enabled_ = true; }

 private:
  bool pathfinder_enabled_ = false;
  std::string idle_ = "//void, Obj This\nSleep(100000);\n";
  std::string train_ = "//void, Obj This\nSleep(100000);\n";
  std::string attack_ = "//void, Obj This\nSleep(100000);\n";
  std::string advance_ = "//void, Obj this, point pt\n.FormSetupAndMoveTo(pt, 0, 0, true);\nSleep(100000);\n";
  std::string pathfinder_init_ =
      "//void\n"
      "while (SPFFindAreas_Quant()) Sleep(30);\n"
      "SPFInitData(); Sleep(250);\n"
      "SPFInitDirectionData(); Sleep(250);\n"
      "SPFInitPointToAreaData(); Sleep(250);\n"
      "SPFInitConnectData(); Sleep(250);\n"
      "while (SPFCalcConnectHighRes_Quant()) Sleep(23);\n"
      "SPFIncreaseConnect(); Sleep(250);\n"
      "while (SPFIncreaseConnect_Quant()) Sleep(35);\n"
      "SPFDone();\n";
  std::string ai_ = "// void\nSleep(100000);\n";
};

ClassGraph ai_graph() {
  ClassGraph graph;
  graph.add(bytes_of(R"(<class id="Object" cpp_class="CVXDecor"><properties sight="0"/></class>)"),
            "test_reforged_ai.cpp");
  graph.add(bytes_of(R"(<class id="Unit" parent="Object" cpp_class="CVXUnit">
    <properties maxhealth="200" damage="20" damage_type="slash" range="17" min_range="2" radius="15" sight="500" attack_delay="400"/>
    <method sig="idle" vs="idle.vs"/><method sig="attack" vs="attack.vs"/><method sig="enter" vs="idle.vs"/>
    <method sig="capture" vs="idle.vs"/><method sig="advance" vs="idle.vs"/>
    <method sig="build_catapult" vs="idle.vs"/>
    <method sig="stand_position" vs="idle.vs"/>
    <defaultcmd target=""><cmd name="move"/></defaultcmd>
    <defaultcmd target="Unit"><cmd name="attack"/></defaultcmd>
  </class>)"), "test_reforged_ai.cpp");
  graph.add(bytes_of(R"(<class id="Hero" parent="Unit" cpp_class="CVXHero">
    <properties maxhealth="800" max_army="10" sight="500"/>
    <method sig="advance" vs="advance.vs"/>
  </class>)"), "test_reforged_ai.cpp");
  graph.add(bytes_of(R"(<class id="Building" parent="Object" cpp_class="CVXBuilding">
    <properties maxhealth="3000"/><method sig="idle" vs="idle.vs"/>
    <method sig="train" vs="train.vs"/><method sig="hirehero" vs="train.vs"/>
  </class>)"), "test_reforged_ai.cpp");
  graph.add(bytes_of(R"(<class id="BaseTownhall" parent="Building" cpp_class="CVXBuilding"/>)"),
            "test_reforged_ai.cpp");
  graph.add(bytes_of(R"(<class id="BaseVillage" parent="Building" cpp_class="CVXBuilding"/>)"),
            "test_reforged_ai.cpp");
  graph.add(bytes_of(R"(<class id="Barracks" parent="BaseTownhall" cpp_class="CVXBuilding"/>)"),
            "test_reforged_ai.cpp");
  graph.add(bytes_of(R"(<class id="Village" parent="BaseVillage" cpp_class="CVXBuilding"/>)"),
            "test_reforged_ai.cpp");
  graph.add(bytes_of(R"(<class id="Outpost" parent="Building" cpp_class="CVXBuilding">
    <properties maxhealth="3000"/>
  </class>)"), "test_reforged_ai.cpp");
  graph.add(bytes_of(R"(<class id="Wagon" parent="Unit" cpp_class="CVXWagon">
    <method sig="unload" vs="idle.vs"/>
  </class>)"), "test_reforged_ai.cpp");
  graph.add(bytes_of(R"(<class id="Trader" parent="Wagon" cpp_class="CVXWagon">
    <properties max_load="500"/><method sig="follow" vs="follow.vs"/>
  </class>)"), "test_reforged_ai.cpp");
  graph.add(bytes_of(R"(<class id="ITownhall" parent="BaseTownhall" cpp_class="CVXBuilding">
    <properties race="Iberia"/>
  </class>)"), "test_reforged_ai.cpp");
  graph.add(bytes_of(R"(<class id="IEnchantress" parent="Unit" cpp_class="CVXDruid">
    <properties race="Iberia"/><method sig="teach" vs="idle.vs"/>
  </class>)"), "test_reforged_ai.cpp");
  graph.link();
  return graph;
}

constexpr std::string_view kCommands = R"(<commands>
<cmd name="move" method="move" button="actions/move.bmp"><src obj="Unit"/></cmd>
<cmd name="attack" method="attack" button="actions/attack.bmp">
  <cmdtext target="Unit"/><src obj="Unit"/>
</cmd>
<cmd name="enter" method="enter" button="actions/enter.bmp">
  <cmdtext target="Building"/><src obj="Unit"/>
</cmd>
<cmd name="trainpeasantTest" method="train" param="Unit" traincommand="yes"
     execdelay="8000" button="actions/train.bmp" queueicon="icons/unit.bmp">
  <src obj="Barracks"/>
</cmd>
<cmd name="trainUnit" method="train" param="Unit" traincommand="yes" costgold="1"
     execdelay="8000" button="actions/train.bmp" queueicon="icons/unit.bmp">
  <src obj="Barracks"/>
</cmd>
</commands>)";

std::string commands_with_hero_recruitment() {
  std::string commands(kCommands);
  const std::string_view hero_row = R"(<cmd name="hireheroTest" method="hirehero" param="Hero" traincommand="yes"
     costgold="1" execdelay="8000" button="actions/train.bmp" queueicon="icons/unit.bmp">
  <src obj="Barracks"/>
</cmd>
)";
  commands.insert(commands.rfind("</commands>"), hero_row);
  return commands;
}

constexpr std::string_view kMap = R"(<mapobject>
  <scriptobj class="Barracks" num="0" player="1" x="100" y="100" flags="0xA0400002" dir.x="0" dir.y="1"/>
  <scriptobj class="Unit" num="1" player="1" x="300" y="100" flags="0xA0400002" dir.x="0" dir.y="1"/>
  <scriptobj class="Unit" num="2" player="2" x="700" y="100" flags="0xA0400004" dir.x="0" dir.y="1"/>
  <scriptobj class="Barracks" num="3" player="2" x="900" y="100" flags="0xA0400004" dir.x="0" dir.y="1"/>
</mapobject>)";

struct Fixture {
  script::HostRegistry registry;
  ClassGraph graph = ai_graph();
  Scripts scripts;
  std::string command_text;
  std::vector<std::byte> terrain_bytes;
  std::vector<std::span<const std::byte>> command_docs;
  std::unique_ptr<GameSession> session;

  explicit Fixture(std::string_view commands = kCommands, std::string_view map = kMap,
                   bool with_pathfinder = false)
      : command_text(commands) {
    if (with_pathfinder) scripts.enable_pathfinder();
    command_docs = {bytes_of(command_text)};
    register_all_hosts(registry);
    SessionInputs inputs;
    inputs.classes = &graph;
    inputs.scripts = &scripts;
    inputs.map_objects = bytes_of(map);
    inputs.commands = command_docs;
    inputs.ai_profile = bytes_of("[Scripts]\nMain.vs = void\n");
    auto made = GameSession::create(registry, inputs, 1);
    REQUIRE(made.ok());
    session = std::move(made.value());
    session->set_local_player(0);
    (void)session->start_match(MatchOptions{});
    PlayerTable& players = session->world().players();
    players.setup(0).control = PlayerControl::computer;
    players.setup(0).ai_script = "REFORGED";
    players.setup(0).difficulty = 2;
    players.set_relation_word(0, 1, 0);
    players.set_relation_word(1, 0, 0);
  }

  void add_gold(PlayerId player, std::int32_t gold) {
    EconomySystem* economy = economy_of(session->world());
    REQUIRE(economy != nullptr);
    SettlementInit init;
    init.owner = player;
    init.gold = gold;
    init.max_gold = 10000;
    economy->settlements().create(init);
  }

  void build_land_areas() {
    imperivm::test::Builder terrain;
    terrain.text(imperivm::core::kGridMagic).u32(64).u32(8).u32(1024).u32(1024);
    for (int i = 0; i < 16 * 16; ++i) terrain.u8(1);
    terrain_bytes.assign(terrain.span().begin(), terrain.span().end());
    const auto parsed = imperivm::core::Grid::parse(terrain_bytes);
    REQUIRE(parsed.ok());
    World& world = session->world();
    world.set_terrain(parsed.value());
    MovementSystem* movement = movement_system(world);
    REQUIRE(movement != nullptr);
    movement->set_grid(ObstructionGrid(64, 64));
    world.mutable_lsa().build(world.terrain(), movement->grid());
  }
};

std::string reserve_map(std::int32_t field_soldiers, std::int32_t villages = 0) {
  std::string map = R"(<mapobject>
    <scriptobj class="Barracks" num="0" player="1" x="100" y="100" flags="0xA0400002" dir.x="0" dir.y="1"/>
    <scriptobj class="Hero" num="1" player="1" x="300" y="100" flags="0xA0400002" dir.x="0" dir.y="1"/>
  )";
  for (std::int32_t i = 0; i < field_soldiers; ++i) {
    map += "<scriptobj class=\"Unit\" num=\"" + std::to_string(i + 2) +
           "\" player=\"1\" x=\"" + std::to_string(300 + i % 4 * 30) +
           "\" y=\"" + std::to_string(100 + i / 4 * 30) +
           "\" flags=\"0xA0400002\" dir.x=\"0\" dir.y=\"1\"/>\n";
  }
  for (std::int32_t i = 0; i < villages; ++i) {
    map += "<scriptobj class=\"Village\" num=\"" + std::to_string(field_soldiers + 2 + i) +
           "\" player=\"16\" x=\"" + std::to_string(400 + i * 20) +
           "\" y=\"400\" flags=\"0xA0400002\" dir.x=\"0\" dir.y=\"1\"/>\n";
  }
  map += "</mapobject>";
  return map;
}

std::string conquest_map(std::int32_t field_soldiers, bool include_source_village = false) {
  std::string map = reserve_map(field_soldiers);
  const std::int32_t next = field_soldiers + 2;
  std::string settlements = "<scriptobj class=\"Outpost\" num=\"" + std::to_string(next) +
      "\" player=\"2\" x=\"500\" y=\"100\" flags=\"0xA0400002\" dir.x=\"0\" dir.y=\"1\"/>\n";
  settlements += "<scriptobj class=\"Village\" num=\"" + std::to_string(next + 1) +
      "\" player=\"" + std::string(include_source_village ? "1" : "2") +
      "\" x=\"650\" y=\"100\" flags=\"0xA0400002\" dir.x=\"0\" dir.y=\"1\"/>\n";
  if (include_source_village) {
    settlements += "<scriptobj class=\"Village\" num=\"" + std::to_string(next + 2) +
        "\" player=\"1\" x=\"700\" y=\"160\" flags=\"0xA0400002\" dir.x=\"0\" dir.y=\"1\"/>\n";
    settlements += "<scriptobj class=\"Wagon\" num=\"" + std::to_string(next + 3) +
        "\" player=\"1\" x=\"450\" y=\"200\" flags=\"0xA0400002\" dir.x=\"0\" dir.y=\"1\"/>\n";
  }
  map.insert(map.rfind("</mapobject>"), settlements);
  return map;
}

std::string rival_city_map() {
  std::string map = conquest_map(10);
  map.insert(map.rfind("</mapobject>"),
      "<scriptobj class=\"Outpost\" num=\"14\" player=\"1\" x=\"900\" y=\"100\" flags=\"0xA0400002\" dir.x=\"0\" dir.y=\"1\"/>\n"
      "<scriptobj class=\"Unit\" num=\"15\" player=\"2\" x=\"500\" y=\"100\" flags=\"0xA0400004\" dir.x=\"0\" dir.y=\"1\"/>\n"
      "<scriptobj class=\"Unit\" num=\"16\" player=\"2\" x=\"500\" y=\"130\" flags=\"0xA0400004\" dir.x=\"0\" dir.y=\"1\"/>\n");
  return map;
}

std::string fort_defense_map(std::int32_t field_soldiers, std::int32_t enemy_soldiers) {
  std::string map = conquest_map(field_soldiers);
  std::string enemies;
  for (std::int32_t i = 0; i < enemy_soldiers; ++i) {
    enemies += "<scriptobj class=\"Unit\" num=\"" + std::to_string(1000 + i) +
               "\" player=\"2\" x=\"900\" y=\"500\" flags=\"0xA0400004\" dir.x=\"0\" dir.y=\"1\"/>\n";
  }
  map.insert(map.rfind("</mapobject>"), enemies);
  return map;
}

std::vector<ObjectId> fort_enemies(const World& world) {
  std::vector<ObjectId> enemies;
  for (const WorldObject& unit : world.objects()) {
    if (unit.state.owner == 1 && unit.state.flags.is_unit && unit.state.position == Point{900, 500}) {
      enemies.push_back(unit.id);
    }
  }
  return enemies;
}

SettlementId add_stronghold(Fixture& fixture) {
  World& world = fixture.session->world();
  EconomySystem* economy = economy_of(world);
  if (economy == nullptr) return kNoSettlement;
  const World::SettlementIds ids = world.spawn_settlement(0);
  SettlementInit init;
  init.settlement_object = ids.settlement;
  init.holder_object = ids.holder;
  init.warehouse_object = ids.warehouse;
  init.anchor = 1;
  init.owner = 0;
  init.kind = SettlementKind::stronghold;
  init.can_be_captured = true;
  init.can_be_attacked = true;
  init.max_units = 20;
  init.gold = 10000;
  init.max_gold = 10000;
  const SettlementId id = economy->create(world, init);
  return id;
}

SettlementId add_village(Fixture& fixture, ObjectId anchor, PlayerId owner = kNeutralWildlife) {
  World& world = fixture.session->world();
  EconomySystem* economy = economy_of(world);
  if (economy == nullptr) return kNoSettlement;
  const World::SettlementIds ids = world.spawn_settlement(owner);
  SettlementInit init;
  init.settlement_object = ids.settlement;
  init.holder_object = ids.holder;
  init.warehouse_object = ids.warehouse;
  init.anchor = anchor;
  init.owner = owner;
  init.kind = SettlementKind::village;
  init.can_be_captured = true;
  init.max_food = 2000;
  const SettlementId id = economy->create(world, init);
  world.set_owner(anchor, owner);
  return id;
}

SettlementId add_outpost(Fixture& fixture, ObjectId anchor, PlayerId owner,
                         std::int32_t health = 1000, std::int32_t food = 0) {
  World& world = fixture.session->world();
  EconomySystem* economy = economy_of(world);
  if (economy == nullptr) return kNoSettlement;
  const World::SettlementIds ids = world.spawn_settlement(owner);
  SettlementInit init;
  init.settlement_object = ids.settlement;
  init.holder_object = ids.holder;
  init.warehouse_object = ids.warehouse;
  init.anchor = anchor;
  init.owner = owner;
  init.kind = SettlementKind::outpost;
  init.can_be_captured = true;
  init.can_be_attacked = true;
  init.capture_health_percent = 50;
  init.anchor_max_health = 3000;
  init.max_units = 20;
  init.food = food;
  init.max_food = 2000;
  const SettlementId id = economy->create(world, init);
  world.set_owner(anchor, owner);
  if (auto* building = world.find(anchor); building != nullptr) building->state.health = health;
  return id;
}

void prepare_rival_city_campaign(Fixture& fixture) {
  fixture.build_land_areas();
  World& world = fixture.session->world();
  world.players().set_relation_word(0, 2, 0);
  world.players().set_relation_word(2, 0, 0);
  REQUIRE(add_stronghold(fixture) != kNoSettlement);
  EconomySystem* economy = economy_of(world);
  REQUIRE(economy != nullptr);
  const SettlementId defended_city_id = add_outpost(fixture, 13, 2, 1000);
  REQUIRE(defended_city_id != kNoSettlement);
  Settlement* defended_city = economy->find(defended_city_id);
  REQUIRE(defended_city != nullptr);
  defended_city->kind = SettlementKind::stronghold;
  REQUIRE(garrison_enter(world, defended_city_id, 16, false));
  REQUIRE(garrison_enter(world, defended_city_id, 17, false));
  const SettlementId weak_city_id = add_outpost(fixture, 15, 1, 1000);
  REQUIRE(weak_city_id != kNoSettlement);
  Settlement* weak_city = economy->find(weak_city_id);
  REQUIRE(weak_city != nullptr);
  weak_city->kind = SettlementKind::stronghold;
  REQUIRE(add_village(fixture, 14, 2) != kNoSettlement);
  HeroSystem* heroes = hero_system_of(world);
  REQUIRE(heroes != nullptr);
  for (ObjectId soldier = 3; soldier <= 12; ++soldier) REQUIRE(heroes->attach(world, soldier, 2));
}

ReforgedAiParams one_tick_policy(std::int32_t reserve = 0) {
  return ReforgedAiParams{1000, 1, 100, 50, 500, reserve, 100, 45, 4};
}

}  // namespace

TEST(reforged_ai_trains_from_an_affordable_building_row) {
  Fixture f;
  f.add_gold(0, 500);
  const ObjectId barracks = 1;
  Selection& selection = f.session->selections().player(0);
  selection.add(1);
  CommandBar bar(*f.session);
  const ObjectId selected_building = barracks;
  f.session->selections().assign(0, std::span<const ObjectId>(&selected_building, 1));
  const std::vector<CommandButton> buttons = bar.describe(0);
  const auto train = std::find_if(buttons.begin(), buttons.end(), [](const CommandButton& button) {
    return button.name == "trainUnit";
  });
  REQUIRE(train != buttons.end());
  CHECK(train->enabled);
  f.session->selections().assign(0, std::span<const ObjectId>(&selected_building, 0));
  selection.add(2);
  f.session->reforged_ai().set_params(0, one_tick_policy(100));

  f.session->reforged_ai().tick(1000, 1000);

  const CommandSystem* commands = command_system(f.session->world());
  REQUIRE(commands != nullptr);
  CHECK(commands->command_count_named(barracks, "trainUnit") == 1);
  CHECK(f.session->reforged_ai().army_task(barracks) == ReforgedArmyTask::train);
  CHECK(commands->command_count_named(barracks, "trainpeasantTest") == 0);
  REQUIRE(selection.ids().size() == 1);
  CHECK(selection.ids()[0] == 2);
}

TEST(reforged_ai_counts_nearby_field_reserves_when_recruiting_heroes) {
  const std::string recruit_commands = commands_with_hero_recruitment();
  Fixture f(recruit_commands, reserve_map(35));
  const SettlementId stronghold = add_stronghold(f);
  EconomySystem* economy = economy_of(f.session->world());
  REQUIRE(economy != nullptr);
  REQUIRE(stronghold != kNoSettlement);
  for (ObjectId soldier = 3; soldier <= 6; ++soldier) {
    REQUIRE(garrison_enter(f.session->world(), stronghold, soldier, false));
  }
  CommandBar bar(*f.session);
  const ObjectId barracks = 1;
  f.session->selections().assign(0, std::span<const ObjectId>(&barracks, 1));
  const auto buttons = bar.describe(0);
  CHECK(std::ranges::any_of(buttons, [](const CommandButton& button) {
    return button.name == "hireheroTest" && button.enabled;
  }));
  ReforgedAiParams policy = one_tick_policy();
  policy.attack_army_size = 10;
  f.session->reforged_ai().set_params(0, policy);

  f.session->reforged_ai().tick(1000, 1000);

  const CommandSystem* commands = command_system(f.session->world());
  REQUIRE(commands != nullptr);
  CHECK(commands->command_count_named(1, "hireheroTest") == 1);
}

TEST(reforged_ai_sends_field_recruits_into_a_hero_garrison) {
  Fixture f(kCommands, reserve_map(5));
  const SettlementId stronghold = add_stronghold(f);
  REQUIRE(stronghold != kNoSettlement);
  REQUIRE(garrison_enter(f.session->world(), stronghold, 2, false));
  for (ObjectId soldier = 4; soldier <= 7; ++soldier) {
    REQUIRE(garrison_enter(f.session->world(), stronghold, soldier, false));
  }
  const HeroSystem* heroes = hero_system_of(f.session->world());
  REQUIRE(heroes != nullptr);
  REQUIRE(heroes->hero(2) != nullptr);
  f.session->reforged_ai().set_params(0, one_tick_policy());

  f.session->reforged_ai().tick(1000, 1000);

  const CommandSystem* commands = command_system(f.session->world());
  REQUIRE(commands != nullptr);
  const auto* queue = commands->find(3);
  REQUIRE(queue != nullptr);
  REQUIRE(queue->running() != nullptr);
  CHECK(queue->running()->verb == "enter");
  CHECK(queue->running()->object == 1);
  CHECK(heroes->hero_of(3) == kNoObject);

  REQUIRE(garrison_enter(f.session->world(), stronghold, 3, false));
  f.session->reforged_ai().tick(2000, 1000);

  CHECK(heroes->hero_of(3) == 2);
  for (ObjectId soldier = 4; soldier <= 7; ++soldier) {
    CHECK(heroes->hero_of(soldier) == kNoObject);
  }
}

TEST(reforged_ai_reinforces_a_distant_hero_from_a_captured_teuton_tent) {
  Fixture f(kCommands, reserve_map(1, 1));
  auto& world = f.session->world();
  const auto city = add_stronghold(f);
  const auto tent = add_outpost(f, 4, 0);
  REQUIRE(city != kNoSettlement);
  REQUIRE(tent != kNoSettlement);
  economy_of(world)->find(tent)->kind = SettlementKind::teuton_tent;
  world.find(4)->state.position = {1500, 100};
  REQUIRE(garrison_enter(world, city, 2, false));
  REQUIRE(garrison_enter(world, tent, 3, false));
  f.session->reforged_ai().set_params(0, one_tick_policy());
  f.session->reforged_ai().tick(1000, 1000);
  const auto* queue = command_system(world)->find(3);
  REQUIRE(queue != nullptr);
  REQUIRE(queue->running() != nullptr);
  CHECK(queue->running()->verb == "enter");
  CHECK(queue->running()->object == 1);
  CHECK(hero_system_of(world)->hero_of(3) == kNoObject);
}

TEST(reforged_ai_rebuilds_a_garrisoned_company_after_a_march) {
  Fixture f(kCommands, reserve_map(14));
  World& world = f.session->world();
  const SettlementId stronghold = add_stronghold(f);
  REQUIRE(stronghold != kNoSettlement);
  auto* movement = movement_system(world);
  REQUIRE(movement != nullptr);
  auto& previous_march = movement->formation_of(2);
  previous_march.path = true;
  previous_march.going_on = true;
  REQUIRE(garrison_enter(world, stronghold, 2, false));
  for (ObjectId soldier = 3; soldier <= 16; ++soldier) {
    REQUIRE(garrison_enter(world, stronghold, soldier, false));
  }
  f.session->reforged_ai().set_params(0, one_tick_policy());

  f.session->reforged_ai().tick(1000, 1000);

  const auto* heroes = hero_system_of(world);
  REQUIRE(heroes != nullptr);
  REQUIRE(heroes->hero(2) != nullptr);
  CHECK(heroes->hero(2)->army.size() == 10);
}

TEST(reforged_ai_can_use_reserved_gold_to_replace_its_only_hero) {
  Fixture f(commands_with_hero_recruitment(), kMap);
  REQUIRE(add_stronghold(f) != kNoSettlement);
  f.session->reforged_ai().set_params(0, one_tick_policy(10000));

  f.session->reforged_ai().tick(1000, 1000);

  const auto* commands = command_system(f.session->world());
  REQUIRE(commands != nullptr);
  CHECK(commands->command_count_named(1, "hireheroTest") == 1);
}

TEST(reforged_ai_musters_surplus_from_a_full_city_to_a_field_hero) {
  Fixture f(kCommands, reserve_map(20));
  f.build_land_areas();
  const SettlementId stronghold = add_stronghold(f);
  REQUIRE(stronghold != kNoSettlement);
  for (ObjectId soldier = 3; soldier <= 22; ++soldier) {
    REQUIRE(garrison_enter(f.session->world(), stronghold, soldier, false));
  }
  const EconomySystem* economy = economy_of(f.session->world());
  REQUIRE(economy != nullptr);
  const Settlement* town = economy->settlements().find(stronghold);
  REQUIRE(town != nullptr);
  CHECK(town->holder.count() == town->holder.max_units);
  f.session->reforged_ai().set_params(0, one_tick_policy());

  f.session->reforged_ai().tick(1000, 1000);

  const CommandSystem* commands = command_system(f.session->world());
  REQUIRE(commands != nullptr);
  const CommandQueue* queue = commands->find(3);
  REQUIRE(queue != nullptr);
  REQUIRE(queue->running() != nullptr);
  CHECK(queue->running()->verb == "move");
  CHECK(queue->running()->object == 2);
  CHECK(f.session->world().find(2)->state.is_held() == false);
}

TEST(reforged_ai_hires_another_hero_for_surplus_beyond_a_full_city_hero) {
  const std::string recruit_commands = commands_with_hero_recruitment();
  Fixture f(recruit_commands, reserve_map(24));
  const SettlementId stronghold = add_stronghold(f);
  REQUIRE(stronghold != kNoSettlement);
  EconomySystem* economy = economy_of(f.session->world());
  REQUIRE(economy != nullptr);
  Settlement* town = economy->find(stronghold);
  REQUIRE(town != nullptr);
  town->holder.max_units = 40;
  REQUIRE(garrison_enter(f.session->world(), stronghold, 2, false));
  for (ObjectId soldier = 3; soldier <= 26; ++soldier) {
    REQUIRE(garrison_enter(f.session->world(), stronghold, soldier, false));
  }
  HeroSystem* heroes = hero_system_of(f.session->world());
  REQUIRE(heroes != nullptr);
  for (ObjectId soldier = 3; soldier <= 12; ++soldier) {
    REQUIRE(heroes->attach(f.session->world(), soldier, 2));
  }
  REQUIRE(heroes->hero(2) != nullptr);
  CHECK(heroes->hero(2)->army.size() == 10);
  ReforgedAiParams policy = one_tick_policy(10000);
  policy.attack_army_size = 10;
  f.session->reforged_ai().set_params(0, policy);

  f.session->reforged_ai().tick(1000, 1000);

  const CommandSystem* commands = command_system(f.session->world());
  REQUIRE(commands != nullptr);
  CHECK(commands->command_count_named(1, "hireheroTest") == 1);
  CHECK(town->holder.count() <= town->holder.max_units);
}

TEST(reforged_ai_keeps_four_garrison_reserves_out_of_hero_companies) {
  const std::string recruit_commands = commands_with_hero_recruitment();
  Fixture f(recruit_commands, reserve_map(6, 3));
  f.build_land_areas();
  const SettlementId stronghold = add_stronghold(f);
  REQUIRE(stronghold != kNoSettlement);
  for (ObjectId village_anchor = 9; village_anchor <= 11; ++village_anchor) {
    const SettlementId village_id = add_village(f, village_anchor);
    REQUIRE(village_id != kNoSettlement);
    const EconomySystem* economy = economy_of(f.session->world());
    REQUIRE(economy != nullptr);
    const Settlement* village = economy->settlements().find(village_id);
    REQUIRE(village != nullptr);
    CHECK(village->is_village());
    CHECK(village->independent());
  }
  REQUIRE(garrison_enter(f.session->world(), stronghold, 2, false));
  for (ObjectId soldier = 3; soldier <= 8; ++soldier) {
    REQUIRE(garrison_enter(f.session->world(), stronghold, soldier, false));
  }
  const EconomySystem* economy = economy_of(f.session->world());
  REQUIRE(economy != nullptr);
  const Settlement* town = economy->settlements().find(stronghold);
  REQUIRE(town != nullptr);
  CHECK(town->holder.units.size() == 7);
  CHECK(f.session->world().find(2)->state.holder == town->holder.object);
  const HeroSystem* heroes = hero_system_of(f.session->world());
  REQUIRE(heroes != nullptr);
  REQUIRE(heroes->hero(2) != nullptr);
  CHECK(heroes->hero(2)->army.empty());
  f.session->reforged_ai().set_params(0, one_tick_policy());

  f.session->reforged_ai().tick(1000, 1000);

  const CommandSystem* commands = command_system(f.session->world());
  REQUIRE(commands != nullptr);
  std::int32_t attached = 0;
  std::int32_t scouts = 0;
  std::int32_t reserves = 0;
  for (ObjectId soldier = 3; soldier <= 8; ++soldier) {
    if (heroes->hero_of(soldier) != kNoObject) {
      ++attached;
    } else {
      const CommandQueue* queue = commands->find(soldier);
      if (queue != nullptr && queue->running() != nullptr && queue->running()->name == "Reforged scout") {
        ++scouts;
      } else {
        ++reserves;
      }
    }
  }
  CHECK(attached == 0);
  CHECK(scouts == 2);
  CHECK(reserves == 4);
  for (ObjectId soldier = 3; soldier <= 8; ++soldier) {
    const CommandQueue* queue = commands->find(soldier);
    if (queue != nullptr && queue->running() != nullptr && queue->running()->name == "Reforged scout") {
      CHECK(f.session->reforged_ai().army_task(soldier) == ReforgedArmyTask::conquer_village);
    } else {
      CHECK(f.session->reforged_ai().army_task(soldier) == ReforgedArmyTask::defend);
    }
  }
}

TEST(reforged_ai_sends_surplus_garrison_scouts_to_neutral_villages_and_forts) {
  Fixture f(kCommands, reserve_map(6, 2));
  f.build_land_areas();
  const SettlementId stronghold = add_stronghold(f);
  const SettlementId village = add_village(f, 9);
  const SettlementId fort = add_outpost(f, 10, kNeutralWildlife);
  REQUIRE(stronghold != kNoSettlement);
  REQUIRE(village != kNoSettlement);
  REQUIRE(fort != kNoSettlement);
  for (ObjectId soldier = 3; soldier <= 8; ++soldier) {
    REQUIRE(garrison_enter(f.session->world(), stronghold, soldier, false));
  }
  f.session->reforged_ai().set_params(0, one_tick_policy());

  f.session->reforged_ai().tick(1000, 1000);

  const CommandSystem* commands = command_system(f.session->world());
  REQUIRE(commands != nullptr);
  std::vector<ObjectId> scouts;
  std::vector<ObjectId> targets;
  for (ObjectId soldier = 3; soldier <= 8; ++soldier) {
    const CommandQueue* queue = commands->find(soldier);
    if (queue == nullptr || queue->running() == nullptr || queue->running()->name != "Reforged scout") continue;
    scouts.push_back(soldier);
    targets.push_back(queue->running()->object);
  }
  REQUIRE(scouts.size() == 2);
  CHECK(std::ranges::find(targets, 9) != targets.end());
  CHECK(std::ranges::find(targets, 10) != targets.end());
  for (const ObjectId scout : scouts) {
    CHECK(f.session->reforged_ai().army_task(scout) == ReforgedArmyTask::conquer_village);
  }
  for (ObjectId soldier = 3; soldier <= 8; ++soldier) {
    if (std::ranges::find(scouts, soldier) == scouts.end()) {
      const CommandQueue* queue = commands->find(soldier);
      CHECK(queue == nullptr || queue->running() == nullptr || queue->running()->name != "Reforged scout");
    }
  }
}

TEST(reforged_ai_scouts_neutral_targets_without_lsa_data) {
  Fixture f(kCommands, reserve_map(2, 2));
  World& world = f.session->world();
  REQUIRE(world.lsa().size() == 0);
  const SettlementId village = add_village(f, 5);
  const SettlementId fort = add_outpost(f, 6, kNeutralWildlife);
  REQUIRE(village != kNoSettlement);
  REQUIRE(fort != kNoSettlement);
  f.session->reforged_ai().set_params(0, one_tick_policy());

  f.session->reforged_ai().tick(1000, 1000);

  const CommandSystem* commands = command_system(world);
  REQUIRE(commands != nullptr);
  const CommandQueue* village_order = commands->find(3);
  const CommandQueue* fort_order = commands->find(4);
  REQUIRE(village_order != nullptr);
  REQUIRE(fort_order != nullptr);
  REQUIRE(village_order->running() != nullptr);
  REQUIRE(fort_order->running() != nullptr);
  const EconomySystem* economy = economy_of(world);
  REQUIRE(economy != nullptr);
  const Settlement* village_settlement = economy->find(village);
  const Settlement* fort_settlement = economy->find(fort);
  REQUIRE(village_settlement != nullptr);
  REQUIRE(fort_settlement != nullptr);
  CHECK(village_order->running()->name == "Reforged scout");
  CHECK(fort_order->running()->name == "Reforged scout");
  CHECK(village_order->running()->object != fort_order->running()->object);
  const std::vector<ObjectId> targets{village_order->running()->object, fort_order->running()->object};
  CHECK(std::ranges::find(targets, village_settlement->anchor) != targets.end());
  CHECK(std::ranges::find(targets, fort_settlement->anchor) != targets.end());
}

TEST(reforged_ai_marches_distant_conquests_in_hero_formation) {
  Fixture f(kCommands, conquest_map(5), true);
  f.build_land_areas();
  World& world = f.session->world();
  MovementSystem* movement = movement_system(world);
  REQUIRE(movement != nullptr);
  imperivm::core::Result<FormationTable> formations = FormationTable::parse(bytes_of(R"(<Formations>
      <Default Name="Front"/>
      <FormationClass Name="Front" Width="2" Height="1" OffsetFrontLineByY="60"
        OffsetWingsByX="80" OffsetWingsByY="-40">
        <Class Name="Unit" CentralBlock="1"/>
      </FormationClass>
    </Formations>)"));
  REQUIRE(formations.ok());
  movement->set_formations(std::move(formations.value()));
  REQUIRE(add_stronghold(f) != kNoSettlement);
  REQUIRE(add_outpost(f, 8, 1, 3000) != kNoSettlement);
  REQUIRE(add_village(f, 9, 1) != kNoSettlement);
  world.find(8)->state.position = {900, 100};
  world.find(9)->state.position = {950, 300};
  HeroSystem* heroes = hero_system_of(world);
  REQUIRE(heroes != nullptr);
  REQUIRE(heroes->attach(world, 3, 2));
  REQUIRE(heroes->attach(world, 4, 2));
  REQUIRE(heroes->attach(world, 5, 2));
  REQUIRE(heroes->attach(world, 6, 2));
  CommandSystem* commands = command_system(world);
  REQUIRE(commands != nullptr);
  f.session->reforged_ai().set_params(0, one_tick_policy());

  f.session->reforged_ai().tick(1000, 1000);
  f.session->advance(1, 1000);

  const CommandQueue* queue = commands->find(2);
  REQUIRE(queue != nullptr);
  REQUIRE(queue->running() != nullptr);
  CHECK(queue->running()->verb == "advance");
  CHECK(queue->running()->object == 8);
  CHECK(queue->running()->started);
  const SessionReport report = f.session->report();
  CHECK(report.traps.empty());
  const Formation* formation = movement->formation(2);
  REQUIRE(formation != nullptr);
  CHECK(formation->path);
  CHECK(formation->route.points.size() > 1);
  for (ObjectId soldier = 3; soldier <= 6; ++soldier) {
    const FormationSlot* slot = formation->slot_of(soldier);
    REQUIRE(slot != nullptr);
    CHECK(slot->sample != kNoSample);
    const MoveState* state = movement->find(soldier);
    REQUIRE(state != nullptr);
    CHECK(state->form_aimed);
  }
}

TEST(reforged_ai_detours_a_campaign_march_to_a_nearby_village) {
  Fixture f(kCommands, conquest_map(3));
  f.build_land_areas();
  World& world = f.session->world();
  const SettlementId stronghold = add_stronghold(f);
  const SettlementId objective = add_outpost(f, 6, 1, 3000);
  const SettlementId village_id = add_village(f, 7, 1);
  REQUIRE(stronghold != kNoSettlement);
  REQUIRE(objective != kNoSettlement);
  REQUIRE(village_id != kNoSettlement);
  EconomySystem* economy = economy_of(world);
  REQUIRE(economy != nullptr);
  Settlement* enemy_stronghold = economy->find(objective);
  REQUIRE(enemy_stronghold != nullptr);
  enemy_stronghold->kind = SettlementKind::stronghold;
  HeroSystem* heroes = hero_system_of(world);
  REQUIRE(heroes != nullptr);
  REQUIRE(heroes->attach(world, 3, 2));
  REQUIRE(heroes->attach(world, 4, 2));
  CommandSystem* commands = command_system(world);
  REQUIRE(commands != nullptr);
  Command march;
  march.arg_kind = CommandArgKind::point;
  march.point = world.resolve_position(6);
  march.object = 6;
  march.name = "Reforged march";
  REQUIRE(commands->set_command(world, 2, "advance", march) != 0);
  f.session->reforged_ai().set_params(0, one_tick_policy());

  f.session->reforged_ai().tick(1000, 1000);

  const CommandQueue* queue = commands->find(2);
  REQUIRE(queue != nullptr);
  REQUIRE(queue->running() != nullptr);
  CHECK(queue->running()->verb == "capture");
  CHECK(queue->running()->object == 7);
}

TEST(reforged_ai_attacks_a_fort_until_it_can_be_captured) {
  Fixture f(kCommands, conquest_map(3));
  f.build_land_areas();
  World& world = f.session->world();
  REQUIRE(add_stronghold(f) != kNoSettlement);
  const SettlementId fort_id = add_outpost(f, 6, 1, 3000);
  REQUIRE(fort_id != kNoSettlement);
  HeroSystem* heroes = hero_system_of(world);
  REQUIRE(heroes != nullptr);
  REQUIRE(heroes->attach(world, 3, 2));
  REQUIRE(heroes->attach(world, 4, 2));
  CommandSystem* commands = command_system(world);
  REQUIRE(commands != nullptr);
  f.session->reforged_ai().set_params(0, one_tick_policy());

  f.session->reforged_ai().tick(1000, 1000);

  const CommandQueue* queue = commands->find(2);
  REQUIRE(queue != nullptr);
  REQUIRE(queue->running() != nullptr);
  CHECK(queue->running()->verb == "attack");
  CHECK(queue->running()->object == 6);

  REQUIRE(world.set_health(6, 1400));
  f.session->reforged_ai().tick(2000, 1000);

  queue = commands->find(2);
  REQUIRE(queue != nullptr);
  REQUIRE(queue->running() != nullptr);
  CHECK(queue->running()->verb == "capture");
  CHECK(queue->running()->object == 6);
  CHECK(f.session->reforged_ai().army_task(2) == ReforgedArmyTask::siege_fort);
}

TEST(reforged_ai_intercepts_threats_near_a_friendly_fort) {
  Fixture f(kCommands, fort_defense_map(4, 1));
  f.build_land_areas();
  World& world = f.session->world();
  REQUIRE(add_stronghold(f) != kNoSettlement);
  const SettlementId fort_id = add_outpost(f, 8, 0);
  REQUIRE(fort_id != kNoSettlement);
  world.find(8)->state.position = {900, 500};
  HeroSystem* heroes = hero_system_of(world);
  REQUIRE(heroes != nullptr);
  for (ObjectId soldier = 3; soldier <= 6; ++soldier) REQUIRE(heroes->attach(world, soldier, 2));
  f.session->reforged_ai().set_params(0, one_tick_policy());

  f.session->reforged_ai().tick(1000, 1000);

  const CommandSystem* commands = command_system(world);
  REQUIRE(commands != nullptr);
  const CommandQueue* queue = commands->find(2);
  REQUIRE(queue != nullptr);
  REQUIRE(queue->running() != nullptr);
  const std::vector<ObjectId> enemies = fort_enemies(world);
  REQUIRE(enemies.size() == 1);
  CHECK(queue->running()->verb == "attack");
  CHECK(queue->running()->object == enemies.front());
  CHECK(f.session->reforged_ai().army_task(2) == ReforgedArmyTask::defend_fort);
}

TEST(reforged_ai_garrisons_an_outmatched_company_at_a_friendly_fort) {
  Fixture f(kCommands, fort_defense_map(2, 8));
  f.build_land_areas();
  World& world = f.session->world();
  REQUIRE(add_stronghold(f) != kNoSettlement);
  const SettlementId fort_id = add_outpost(f, 6, 0);
  REQUIRE(fort_id != kNoSettlement);
  world.find(6)->state.position = {900, 500};
  EconomySystem* economy = economy_of(world);
  REQUIRE(economy != nullptr);
  Settlement* fort = economy->find(fort_id);
  REQUIRE(fort != nullptr);
  fort->holder.max_units = 3;
  HeroSystem* heroes = hero_system_of(world);
  REQUIRE(heroes != nullptr);
  REQUIRE(heroes->attach(world, 3, 2));
  REQUIRE(heroes->attach(world, 4, 2));
  f.session->reforged_ai().set_params(0, one_tick_policy());

  f.session->reforged_ai().tick(1000, 1000);

  const CommandSystem* commands = command_system(world);
  REQUIRE(commands != nullptr);
  const CommandQueue* queue = commands->find(2);
  REQUIRE(queue != nullptr);
  REQUIRE(queue->running() != nullptr);
  CHECK(queue->running()->verb == "enter");
  CHECK(queue->running()->object == 6);
  CHECK(f.session->reforged_ai().army_task(2) == ReforgedArmyTask::defend_fort);
}

TEST(reforged_ai_does_not_overfill_a_fort_with_a_defending_company) {
  Fixture f(kCommands, fort_defense_map(3, 8));
  f.build_land_areas();
  World& world = f.session->world();
  REQUIRE(add_stronghold(f) != kNoSettlement);
  const SettlementId fort_id = add_outpost(f, 7, 0);
  REQUIRE(fort_id != kNoSettlement);
  world.find(7)->state.position = {900, 500};
  EconomySystem* economy = economy_of(world);
  REQUIRE(economy != nullptr);
  Settlement* fort = economy->find(fort_id);
  REQUIRE(fort != nullptr);
  fort->holder.max_units = 3;
  REQUIRE(garrison_enter(world, fort_id, 3, false));
  world.find(3)->state.flags.no_ai = true;
  HeroSystem* heroes = hero_system_of(world);
  REQUIRE(heroes != nullptr);
  REQUIRE(heroes->attach(world, 4, 2));
  REQUIRE(heroes->attach(world, 5, 2));
  f.session->reforged_ai().set_params(0, one_tick_policy());

  f.session->reforged_ai().tick(1000, 1000);

  const CommandSystem* commands = command_system(world);
  REQUIRE(commands != nullptr);
  const CommandQueue* queue = commands->find(2);
  REQUIRE(queue != nullptr);
  REQUIRE(queue->running() != nullptr);
  CHECK(queue->running()->verb != "enter");
  CHECK(queue->running()->verb != "attack");
  CHECK(fort->holder.count() == 1);
}

TEST(reforged_ai_releases_a_fort_defense_when_the_threat_is_gone) {
  Fixture f(kCommands, fort_defense_map(4, 8));
  f.build_land_areas();
  World& world = f.session->world();
  REQUIRE(add_stronghold(f) != kNoSettlement);
  const SettlementId fort_id = add_outpost(f, 8, 0);
  REQUIRE(fort_id != kNoSettlement);
  world.find(8)->state.position = {900, 500};
  HeroSystem* heroes = hero_system_of(world);
  REQUIRE(heroes != nullptr);
  for (ObjectId soldier = 3; soldier <= 6; ++soldier) REQUIRE(heroes->attach(world, soldier, 2));
  f.session->reforged_ai().set_params(0, one_tick_policy());

  f.session->reforged_ai().tick(1000, 1000);
  CommandSystem* commands = command_system(world);
  REQUIRE(commands != nullptr);
  const CommandQueue* defended = commands->find(2);
  REQUIRE(defended != nullptr);
  REQUIRE(defended->running() != nullptr);
  CHECK(defended->running()->verb == "enter");
  const std::vector<ObjectId> enemies = fort_enemies(world);
  REQUIRE(enemies.size() == 8);
  REQUIRE(garrison_enter(world, fort_id, 2, false));
  for (ObjectId soldier = 3; soldier <= 6; ++soldier) {
    REQUIRE(garrison_enter(world, fort_id, soldier, false));
  }
  for (const ObjectId enemy : enemies) REQUIRE(world.set_health(enemy, 0));

  f.session->reforged_ai().tick(2000, 1000);

  const CommandQueue* released = commands->find(2);
  REQUIRE(released != nullptr);
  REQUIRE(released->running() != nullptr);
  CHECK(released->running()->verb == "move");
}

TEST(reforged_ai_commits_to_the_weakest_attainable_enemy_city) {
  Fixture f(kCommands, rival_city_map());
  prepare_rival_city_campaign(f);
  f.session->reforged_ai().set_params(0, one_tick_policy());

  f.session->reforged_ai().tick(1000, 1000);

  const CommandSystem* commands = command_system(f.session->world());
  REQUIRE(commands != nullptr);
  const CommandQueue* queue = commands->find(2);
  REQUIRE(queue != nullptr);
  REQUIRE(queue->running() != nullptr);
  CHECK(queue->running()->verb == "advance");
  CHECK(queue->running()->object == 15);
}

TEST(reforged_ai_resumes_its_city_campaign_after_a_side_conquest) {
  Fixture f(kCommands, rival_city_map());
  prepare_rival_city_campaign(f);
  f.session->reforged_ai().set_params(0, one_tick_policy());
  World& world = f.session->world();
  CommandSystem* commands = command_system(world);
  REQUIRE(commands != nullptr);

  f.session->reforged_ai().tick(1000, 1000);
  const CommandQueue* initial = commands->find(2);
  REQUIRE(initial != nullptr);
  REQUIRE(initial->running() != nullptr);
  REQUIRE(initial->running()->object == 15);

  f.session->reforged_ai().tick(2000, 1000);
  const CommandQueue* detour = commands->find(2);
  REQUIRE(detour != nullptr);
  REQUIRE(detour->running() != nullptr);
  CHECK(detour->running()->verb == "capture");
  CHECK(detour->running()->object == 14);

  EconomySystem* economy = economy_of(world);
  REQUIRE(economy != nullptr);
  Settlement* village = economy->settlements().for_object(14);
  REQUIRE(village != nullptr);
  village->owner = 0;
  REQUIRE(world.set_owner(14, 0));
  f.session->reforged_ai().tick(3000, 1000);

  const CommandQueue* resumed = commands->find(2);
  REQUIRE(resumed != nullptr);
  REQUIRE(resumed->running() != nullptr);
  CHECK(resumed->running()->verb == "advance");
  CHECK(resumed->running()->object == 15);
}

TEST(reforged_ai_switches_rivals_when_its_city_is_no_longer_capturable) {
  Fixture f(kCommands, rival_city_map());
  prepare_rival_city_campaign(f);
  f.session->reforged_ai().set_params(0, one_tick_policy());
  World& world = f.session->world();
  EconomySystem* economy = economy_of(world);
  REQUIRE(economy != nullptr);
  Settlement* city = economy->settlements().for_object(15);
  REQUIRE(city != nullptr);
  const CommandSystem* commands = command_system(world);
  REQUIRE(commands != nullptr);

  f.session->reforged_ai().tick(1000, 1000);
  const CommandQueue* queue = commands->find(2);
  REQUIRE(queue != nullptr);
  REQUIRE(queue->running() != nullptr);
  REQUIRE(queue->running()->object == 15);

  city->can_be_captured = false;
  f.session->reforged_ai().tick(2000, 1000);
  queue = commands->find(2);
  REQUIRE(queue != nullptr);
  REQUIRE(queue->running() != nullptr);
  CHECK(queue->running()->object == 13);
}

TEST(reforged_ai_hands_a_city_march_off_to_capture_on_approach) {
  Fixture f(kCommands, rival_city_map());
  prepare_rival_city_campaign(f);
  f.session->reforged_ai().set_params(0, one_tick_policy());
  World& world = f.session->world();
  EconomySystem* economy = economy_of(world);
  REQUIRE(economy != nullptr);
  Settlement* side_village = economy->settlements().for_object(14);
  REQUIRE(side_village != nullptr);
  CommandSystem* commands = command_system(world);
  REQUIRE(commands != nullptr);

  f.session->reforged_ai().tick(1000, 1000);
  const CommandQueue* marching = commands->find(2);
  REQUIRE(marching != nullptr);
  REQUIRE(marching->running() != nullptr);
  CHECK(marching->running()->verb == "advance");
  CHECK(marching->running()->object == 15);

  side_village->owner = 0;
  REQUIRE(world.set_owner(14, 0));
  WorldObject* leader = world.find(2);
  REQUIRE(leader != nullptr);
  leader->state.position = {850, 100};
  for (ObjectId soldier = 3; soldier <= 12; ++soldier) {
    world.find(soldier)->state.position.x += 550;
  }
  f.session->reforged_ai().tick(2000, 1000);

  const CommandQueue* assault = commands->find(2);
  REQUIRE(assault != nullptr);
  REQUIRE(assault->running() != nullptr);
  CHECK(assault->running()->verb == "capture");
  CHECK(assault->running()->object == 15);
}

TEST(reforged_ai_does_not_send_a_five_soldier_company_to_capture_an_open_city) {
  Fixture f(kCommands, conquest_map(5));
  f.build_land_areas();
  World& world = f.session->world();
  REQUIRE(add_stronghold(f) != kNoSettlement);
  const SettlementId city_id = add_outpost(f, 8, 1, 1000);
  REQUIRE(city_id != kNoSettlement);
  EconomySystem* economy = economy_of(world);
  REQUIRE(economy != nullptr);
  Settlement* city = economy->find(city_id);
  REQUIRE(city != nullptr);
  city->kind = SettlementKind::stronghold;
  HeroSystem* heroes = hero_system_of(world);
  REQUIRE(heroes != nullptr);
  for (ObjectId soldier = 3; soldier <= 7; ++soldier) {
    REQUIRE(heroes->attach(world, soldier, 2));
  }
  f.session->reforged_ai().set_params(0, one_tick_policy());

  f.session->reforged_ai().tick(1000, 1000);

  const CommandSystem* commands = command_system(world);
  REQUIRE(commands != nullptr);
  const CommandQueue* queue = commands->find(2);
  CHECK(queue == nullptr || queue->running() == nullptr ||
        (queue->running()->verb != "capture" && queue->running()->verb != "attack"));
}

TEST(reforged_ai_action_score_uses_strength_and_city_size_thresholds) {
  const ReforgedActionScore undersized = reforged_action_score(5, 1000, 0, 10, 90);
  CHECK(undersized.foolishness == 100);
  CHECK(!undersized.allowed);

  const ReforgedActionScore outmatched = reforged_action_score(10, 100, 200, 10, 100);
  CHECK(outmatched.foolishness > 0);
  CHECK(!outmatched.allowed);

  const ReforgedActionScore strong = reforged_action_score(10, 200, 200, 10, 100);
  CHECK(strong.foolishness == 0);
  CHECK(strong.allowed);

  const ReforgedActionScore advanced_policy = reforged_action_score(10, 100, 100, 10, 110);
  CHECK(!advanced_policy.allowed);
}

TEST(reforged_ai_allows_a_well_manned_company_to_capture_an_open_city) {
  Fixture f(kCommands, conquest_map(10));
  f.build_land_areas();
  World& world = f.session->world();
  REQUIRE(add_stronghold(f) != kNoSettlement);
  const SettlementId city_id = add_outpost(f, 13, 1, 1000);
  REQUIRE(city_id != kNoSettlement);
  EconomySystem* economy = economy_of(world);
  REQUIRE(economy != nullptr);
  Settlement* city = economy->find(city_id);
  REQUIRE(city != nullptr);
  city->kind = SettlementKind::stronghold;
  HeroSystem* heroes = hero_system_of(world);
  REQUIRE(heroes != nullptr);
  for (ObjectId soldier = 3; soldier <= 12; ++soldier) {
    REQUIRE(heroes->attach(world, soldier, 2));
  }
  f.session->reforged_ai().set_params(0, one_tick_policy());

  f.session->reforged_ai().tick(1000, 1000);

  CommandSystem* commands = command_system(world);
  REQUIRE(commands != nullptr);
  const CommandQueue* queue = commands->find(2);
  REQUIRE(queue != nullptr);
  REQUIRE(queue->running() != nullptr);
  CHECK(queue->running()->verb == "capture");
  CHECK(queue->running()->object == 13);

  // A soldier at the last formation station must join the ongoing capture.
  REQUIRE(commands->set_command(world, 3, "stand_position", Command{}) != 0);
  f.session->advance(1, 1000);
  f.session->reforged_ai().tick(2000, 1000);
  const auto* follower = commands->find(3);
  REQUIRE(follower != nullptr);
  REQUIRE(follower->running() != nullptr);
  CHECK(follower->running()->verb == "capture");
  CHECK(follower->running()->object == 13);
}

TEST(reforged_ai_reassesses_city_assaults_after_company_losses) {
  Fixture f(kCommands, conquest_map(10));
  f.build_land_areas();
  World& world = f.session->world();
  REQUIRE(add_stronghold(f) != kNoSettlement);
  const SettlementId city_id = add_outpost(f, 13, 1, 1000);
  REQUIRE(city_id != kNoSettlement);
  REQUIRE(add_village(f, 14, 1) != kNoSettlement);
  EconomySystem* economy = economy_of(world);
  REQUIRE(economy != nullptr);
  Settlement* city = economy->find(city_id);
  REQUIRE(city != nullptr);
  city->kind = SettlementKind::stronghold;
  HeroSystem* heroes = hero_system_of(world);
  REQUIRE(heroes != nullptr);
  for (ObjectId soldier = 3; soldier <= 12; ++soldier) {
    REQUIRE(heroes->attach(world, soldier, 2));
  }
  f.session->reforged_ai().set_params(0, one_tick_policy());

  f.session->reforged_ai().tick(1000, 1000);

  const CommandSystem* commands = command_system(world);
  REQUIRE(commands != nullptr);
  const CommandQueue* queue = commands->find(2);
  REQUIRE(queue != nullptr);
  REQUIRE(queue->running() != nullptr);
  CHECK(queue->running()->verb == "capture");
  CHECK(queue->running()->object == 13);

  for (ObjectId soldier = 3; soldier <= 8; ++soldier) {
    REQUIRE(heroes->detach(world, soldier));
  }
  f.session->reforged_ai().tick(2000, 1000);

  queue = commands->find(2);
  REQUIRE(queue != nullptr);
  REQUIRE(queue->running() != nullptr);
  CHECK(queue->running()->verb == "capture");
  CHECK(queue->running()->object == 14);
}

TEST(reforged_ai_rejects_a_guarded_city_with_insufficient_company_power) {
  std::string map = conquest_map(10);
  std::string guards;
  for (std::int32_t i = 0; i < 15; ++i) {
    guards += "<scriptobj class=\"Unit\" num=\"" + std::to_string(1000 + i) +
              "\" player=\"2\" x=\"500\" y=\"100\" flags=\"0xA0400002\" dir.x=\"0\" dir.y=\"1\"/>\n";
  }
  map.insert(map.rfind("</mapobject>"), guards);
  Fixture f(kCommands, map);
  f.build_land_areas();
  World& world = f.session->world();
  REQUIRE(add_stronghold(f) != kNoSettlement);
  const SettlementId city_id = add_outpost(f, 13, 1, 1000);
  REQUIRE(city_id != kNoSettlement);
  EconomySystem* economy = economy_of(world);
  REQUIRE(economy != nullptr);
  Settlement* city = economy->find(city_id);
  REQUIRE(city != nullptr);
  city->kind = SettlementKind::stronghold;
  HeroSystem* heroes = hero_system_of(world);
  REQUIRE(heroes != nullptr);
  for (ObjectId soldier = 3; soldier <= 12; ++soldier) {
    REQUIRE(heroes->attach(world, soldier, 2));
  }
  std::int32_t garrisoned = 0;
  for (const WorldObject& object : world.objects()) {
    if (object.state.owner != 1 || !object.state.flags.is_unit || object.state.flags.is_hero) continue;
    if (garrison_enter(world, city_id, object.id, false)) ++garrisoned;
  }
  REQUIRE(garrisoned == 15);
  f.session->reforged_ai().set_params(0, one_tick_policy());

  f.session->reforged_ai().tick(1000, 1000);

  const CommandSystem* commands = command_system(world);
  REQUIRE(commands != nullptr);
  const CommandQueue* queue = commands->find(2);
  CHECK(queue == nullptr || queue->running() == nullptr || queue->running()->object != 13);
}

TEST(reforged_ai_keeps_siege_crew_walking_to_the_build_site) {
  std::string map = conquest_map(12);
  map.insert(map.rfind("</mapobject>"),
      R"(<scriptobj class="Outpost" num="16" player="1" x="480" y="180" flags="0xA0400002" dir.x="0" dir.y="1"/>)");
  Fixture f(kCommands, map);
  f.build_land_areas();
  World& world = f.session->world();
  REQUIRE(add_stronghold(f) != kNoSettlement);
  const SettlementId city = add_outpost(f, 15, 1, 1000);
  REQUIRE(city != kNoSettlement);
  const SettlementId engine = add_outpost(f, 17, 0, 1);
  REQUIRE(engine != kNoSettlement);
  auto* economy = economy_of(world);
  REQUIRE(economy != nullptr);
  economy->find(city)->kind = SettlementKind::stronghold;
  auto* heroes = hero_system_of(world);
  auto* commands = command_system(world);
  auto* environment = env_of(world);
  REQUIRE(heroes != nullptr);
  REQUIRE(commands != nullptr);
  REQUIRE(environment != nullptr);
  REQUIRE(heroes->attach(world, 3, 2));
  REQUIRE(heroes->attach(world, 4, 2));
  Command build;
  build.arg_kind = CommandArgKind::object;
  build.object = 17;
  for (ObjectId soldier = 5; soldier <= 14; ++soldier) {
    REQUIRE(commands->set_command(world, soldier, "build_catapult", build) != 0);
  }
  const auto scope = EnvScope::for_building(2);
  environment->env().write_int(scope, "Reforged Siege Gate", 15);
  environment->env().write_int(scope, "Reforged Siege Engine", 17);
  f.session->reforged_ai().set_params(0, one_tick_policy());

  f.session->reforged_ai().tick(1000, 1000);

  CHECK(environment->env().read_int(scope, "Reforged Siege Engine") == 17);
  for (ObjectId soldier = 5; soldier <= 14; ++soldier) {
    const auto* queue = commands->find(soldier);
    REQUIRE(queue != nullptr);
    REQUIRE(queue->running() != nullptr);
    CHECK(queue->running()->verb == "build_catapult");
    CHECK(queue->running()->object == 17);
  }

  // Crew can rejoin the roster while they are still waiting to exit.
  for (ObjectId soldier = 5; soldier <= 12; ++soldier) {
    REQUIRE(garrison_enter(world, engine, soldier, false));
    REQUIRE(heroes->attach(world, soldier, 2));
  }
  f.session->reforged_ai().tick(2000, 1000);
  CHECK(environment->env().read_int(scope, "Reforged Siege Engine") == 17);
  const auto* incoming = commands->find(13);
  REQUIRE(incoming != nullptr);
  REQUIRE(incoming->running() != nullptr);
  CHECK(incoming->running()->verb == "build_catapult");
}

TEST(reforged_ai_stations_and_supplies_a_captured_fort) {
  Fixture f(kCommands, conquest_map(3, true));
  f.build_land_areas();
  World& world = f.session->world();
  REQUIRE(add_stronghold(f) != kNoSettlement);
  const SettlementId fort_id = add_outpost(f, 6, 1, 1000);
  const SettlementId source_id = add_village(f, 7, 0);
  REQUIRE(fort_id != kNoSettlement);
  REQUIRE(source_id != kNoSettlement);
  EconomySystem* economy = economy_of(world);
  REQUIRE(economy != nullptr);
  REQUIRE(economy->set_resource(source_id, Resource::food, 1000));
  world.mutable_gaika().build(world, world.lsa(), economy->settlements());
  const GaikaNode* source_node = world.gaika().find(world.gaika().for_settlement(economy->find(source_id)->object));
  const GaikaNode* fort_node = world.gaika().find(world.gaika().for_settlement(economy->find(fort_id)->object));
  REQUIRE(source_node != nullptr);
  REQUIRE(fort_node != nullptr);
  CHECK(source_node->lsa == fort_node->lsa);
  HeroSystem* heroes = hero_system_of(world);
  REQUIRE(heroes != nullptr);
  REQUIRE(heroes->attach(world, 3, 2));
  REQUIRE(heroes->attach(world, 4, 2));
  REQUIRE(heroes->attach(world, 5, 2));
  CommandSystem* commands = command_system(world);
  REQUIRE(commands != nullptr);
  WorldObject* wagon = world.find(9);
  REQUIRE(wagon != nullptr);
  wagon->state.flags.no_ai = true;
  f.session->reforged_ai().set_params(0, one_tick_policy());

  f.session->reforged_ai().tick(1000, 1000);
  REQUIRE(economy->set_owner(fort_id, 0));

  f.session->reforged_ai().tick(2000, 1000);

  const CommandQueue* hero_queue = commands->find(2);
  REQUIRE(hero_queue != nullptr);
  REQUIRE(hero_queue->running() != nullptr);
  CHECK(hero_queue->running()->verb == "enter");
  CHECK(hero_queue->running()->object == 6);
  for (ObjectId soldier = 3; soldier <= 5; ++soldier) {
    const CommandQueue* queue = commands->find(soldier);
    REQUIRE(queue != nullptr);
    REQUIRE(queue->running() != nullptr);
    CHECK(queue->running()->verb == "enter");
    CHECK(queue->running()->object == 6);
  }

  REQUIRE(garrison_enter(world, fort_id, 2, false));
  for (ObjectId soldier = 3; soldier <= 5; ++soldier) {
    REQUIRE(garrison_enter(world, fort_id, soldier, false));
  }
  f.session->reforged_ai().tick(3000, 1000);

  const Settlement* source = economy->find(source_id);
  const Settlement* fort = economy->find(fort_id);
  REQUIRE(source != nullptr);
  REQUIRE(fort != nullptr);
  CHECK(source->supplied == fort_id);
  CHECK(fort->food() == 0);

  wagon->state.cargo = 500;
  wagon->state.cargo_resource = static_cast<std::int32_t>(Resource::food);
  Command march;
  march.arg_kind = CommandArgKind::point;
  march.point = world.resolve_position(6);
  march.object = 6;
  REQUIRE(commands->set_command(world, wagon->id, "advance", march) != 0);
  Command unload;
  unload.arg_kind = CommandArgKind::object;
  unload.object = 6;
  REQUIRE(commands->add_command(world, wagon->id, false, "unload", unload) != 0);
  economy->route_ai_supplies(world, 0);
  CHECK(source->supplied != fort_id);

  REQUIRE(economy->set_resource(fort_id, Resource::food, 1000));
  f.session->reforged_ai().tick(4000, 1000);

  std::int32_t attached = 0;
  std::int32_t stationed = 0;
  for (ObjectId soldier = 3; soldier <= 5; ++soldier) {
    if (heroes->hero_of(soldier) == 2) ++attached;
    else ++stationed;
    const auto* unit = world.find(soldier);
    REQUIRE(unit != nullptr);
    if (heroes->hero_of(soldier) == kNoObject) CHECK(unit->state.holder == fort->holder.object);
  }
  CHECK(attached == 2);
  CHECK(stationed == 1);
}

TEST(reforged_ai_ticks_automatically_with_the_session_clock) {
  Fixture f;
  f.add_gold(0, 500);
  f.session->reforged_ai().set_params(0, one_tick_policy());

  f.session->advance(1, 1000);

  const CommandSystem* commands = command_system(f.session->world());
  REQUIRE(commands != nullptr);
  CHECK(commands->command_count_named(1, "trainUnit") == 1);
}

TEST(reforged_ai_waits_before_recalling_an_idle_unit_to_a_city) {
  Fixture f(kCommands, reserve_map(1));
  f.build_land_areas();
  World& world = f.session->world();
  REQUIRE(add_stronghold(f) != kNoSettlement);
  REQUIRE(world.find(3) != nullptr);
  world.find(3)->state.position = {1400, 100};
  f.session->reforged_ai().set_params(0, one_tick_policy());

  f.session->reforged_ai().tick(1000, 1000);
  f.session->reforged_ai().tick(29000, 28000);

  const CommandSystem* commands = command_system(world);
  REQUIRE(commands != nullptr);
  const CommandQueue* queue = commands->find(3);
  CHECK(queue == nullptr || queue->running() == nullptr || queue->running()->name != "Reforged rally");
  CHECK(f.session->reforged_ai().army_task(3) == ReforgedArmyTask::none);
  CHECK(kReforgedArmyTasks.size() == 8);

  f.session->reforged_ai().tick(31000, 2000);

  queue = commands->find(3);
  REQUIRE(queue != nullptr);
  REQUIRE(queue->running() != nullptr);
  CHECK(queue->running()->name == "Reforged rally");
  CHECK(queue->running()->object == 1);
  CHECK(f.session->reforged_ai().army_task(3) == ReforgedArmyTask::return_to_base);
}

TEST(reforged_ai_resets_the_stranded_timer_when_a_unit_moves) {
  Fixture f(kCommands, reserve_map(1));
  f.build_land_areas();
  World& world = f.session->world();
  REQUIRE(add_stronghold(f) != kNoSettlement);
  REQUIRE(world.find(3) != nullptr);
  world.find(3)->state.position = {1400, 100};
  CommandSystem* commands = command_system(world);
  REQUIRE(commands != nullptr);
  Command march;
  march.arg_kind = CommandArgKind::point;
  march.point = {900, 100};
  REQUIRE(commands->set_command(world, 3, "move", march) != 0);
  f.session->reforged_ai().set_params(0, one_tick_policy());

  f.session->reforged_ai().tick(1000, 1000);
  world.find(3)->state.position = {1350, 100};
  f.session->reforged_ai().tick(16000, 15000);
  f.session->reforged_ai().tick(45000, 29000);

  const CommandQueue* queue = commands->find(3);
  REQUIRE(queue != nullptr);
  REQUIRE(queue->running() != nullptr);
  CHECK(queue->running()->verb == "move");
  CHECK(queue->running()->name != "Reforged rally");

  f.session->reforged_ai().tick(46000, 1000);

  queue = commands->find(3);
  REQUIRE(queue != nullptr);
  REQUIRE(queue->running() != nullptr);
  CHECK(queue->running()->name == "Reforged rally");
  CHECK(f.session->reforged_ai().army_task(3) == ReforgedArmyTask::return_to_base);
}

TEST(reforged_ai_holds_a_stalled_unit_when_every_city_is_full) {
  Fixture f(kCommands, reserve_map(1));
  f.build_land_areas();
  World& world = f.session->world();
  const SettlementId stronghold = add_stronghold(f);
  REQUIRE(stronghold != kNoSettlement);
  EconomySystem* economy = economy_of(world);
  REQUIRE(economy != nullptr);
  Settlement* home = economy->find(stronghold);
  REQUIRE(home != nullptr);
  home->holder.max_units = home->holder.count();
  REQUIRE(world.find(3) != nullptr);
  world.find(3)->state.position = {1400, 100};
  f.session->reforged_ai().set_params(0, one_tick_policy());

  f.session->reforged_ai().tick(1000, 1000);
  f.session->reforged_ai().tick(31000, 30000);

  CHECK(f.session->reforged_ai().army_task(3) == ReforgedArmyTask::hold);
  const CommandSystem* commands = command_system(world);
  REQUIRE(commands != nullptr);
  const CommandQueue* queue = commands->find(3);
  CHECK(queue == nullptr || queue->running() == nullptr || queue->running()->name != "Reforged rally");
}

TEST(reforged_ai_keeps_its_gold_reserve_before_training) {
  Fixture f;
  f.add_gold(0, 200);
  f.session->reforged_ai().set_params(0, one_tick_policy(250));

  f.session->reforged_ai().tick(1000, 1000);

  const CommandSystem* commands = command_system(f.session->world());
  REQUIRE(commands != nullptr);
  CHECK(commands->command_count_named(1, "trainUnit") == 0);
}

TEST(reforged_ai_reserves_population_in_the_recruiting_town) {
  std::string rows(kCommands);
  const auto cost = rows.find("costgold=");
  REQUIRE(cost != std::string::npos);
  rows.insert(cost, "costpop=\"1\" ");
  Fixture f(rows);
  World& world = f.session->world();
  auto* economy = economy_of(world);
  REQUIRE(economy != nullptr);
  SettlementInit town;
  town.settlement_object = 100;
  town.owner = 0;
  town.gold = 500;
  town.max_gold = 1000;
  town.population = 25;
  town.max_population = 100;
  const auto id = economy->settlements().create(town);
  REQUIRE(economy->add_building(world, id, 1, 3000));
  f.session->reforged_ai().set_params(0, one_tick_policy());

  f.session->reforged_ai().tick(1000, 1000);

  const auto* commands = command_system(world);
  REQUIRE(commands != nullptr);
  CHECK(commands->command_count_named(1, "trainUnit") == 0);
  REQUIRE(economy->set_population(id, 26));

  f.session->reforged_ai().tick(2000, 1000);

  CHECK(commands->command_count_named(1, "trainUnit") == 1);
}

TEST(reforged_ai_issues_training_for_a_nonzero_player_slot) {
  Fixture f;
  f.add_gold(1, 500);
  PlayerSetup& setup = f.session->world().players().setup(1);
  setup.control = PlayerControl::computer;
  setup.ai_script = "REFORGED";
  f.session->reforged_ai().set_params(1, one_tick_policy());

  f.session->reforged_ai().tick(1000, 1000);

  const CommandSystem* commands = command_system(f.session->world());
  REQUIRE(commands != nullptr);
  CHECK(commands->command_count_named(4, "trainUnit") == 1);
}

TEST(reforged_ai_orders_a_sufficient_army_against_the_nearest_enemy_unit) {
  Fixture f;
  World& world = f.session->world();
  REQUIRE(world.find(2) != nullptr);
  REQUIRE(world.find(3) != nullptr);
  CHECK(world.find(2)->state.owner == 0);
  CHECK(world.find(3)->state.owner == 1);
  const CombatSystem* combat = combat_system_of(world);
  REQUIRE(combat != nullptr);
  CHECK(combat->find(2) != nullptr);
  CHECK(combat->find(3) != nullptr);
  f.session->reforged_ai().set_params(0, one_tick_policy());

  f.session->reforged_ai().tick(1000, 1000);

  const CommandSystem* commands = command_system(f.session->world());
  REQUIRE(commands != nullptr);
  CHECK(commands->command_count_named(2, "attack") == 1);
}

TEST(reforged_ai_issues_army_orders_for_a_nonzero_player_slot) {
  Fixture f;
  PlayerSetup& setup = f.session->world().players().setup(1);
  setup.control = PlayerControl::computer;
  setup.ai_script = "REFORGED";
  f.session->reforged_ai().set_params(1, one_tick_policy());

  f.session->reforged_ai().tick(1000, 1000);

  const CommandSystem* commands = command_system(f.session->world());
  REQUIRE(commands != nullptr);
  CHECK(commands->command_count_named(3, "attack") == 1);
}

TEST(reforged_ai_is_deterministic_for_identical_sessions) {
  Fixture first;
  Fixture second;
  first.session->reforged_ai().set_params(0, one_tick_policy());
  second.session->reforged_ai().set_params(0, one_tick_policy());

  first.session->reforged_ai().tick(1000, 1000);
  second.session->reforged_ai().tick(1000, 1000);

  CHECK(first.session->world().state_hash() == second.session->world().state_hash());
}

TEST(reforged_planning_can_finish_after_production) {
  Fixture first;
  Fixture second;
  first.session->reforged_ai().set_params(0, one_tick_policy());
  second.session->reforged_ai().set_params(0, one_tick_policy());

  bool dispatched = false;
  second.session->reforged_ai().set_planning_executor([&](const auto& plan, const auto& production) {
    dispatched = true;
    production();
    plan();
  });
  first.session->reforged_ai().tick(1000, 1000);
  second.session->reforged_ai().tick(1000, 1000);

  CHECK(dispatched);
  CHECK(first.session->world().state_hash() == second.session->world().state_hash());
}

TEST(reforged_profile_is_counted_but_not_started_as_a_script_ai) {
  Fixture f;

  CHECK(is_reforged_ai_profile("reforged"));
  CHECK(f.session->start_ai() == 1);
  CHECK(f.session->scheduler().live_count() == 0);
}

TEST(neural_training_can_raise_and_release_a_towns_training_target) {
  Fixture f(kCommands, reserve_map(10));
  World& world = f.session->world();
  auto* economy = economy_of(world);
  auto* environment = env_of(world);
  REQUIRE(economy != nullptr && environment != nullptr);
  const auto holders = world.spawn_settlement(0);
  SettlementInit town;
  town.kind = SettlementKind::stronghold;
  town.settlement_object = holders.settlement;
  town.holder_object = holders.holder;
  town.warehouse_object = holders.warehouse;
  town.anchor = 1;
  town.owner = 0;
  town.max_units = 100;
  town.food = 1000;
  town.max_food = 1000;
  const auto id = economy->create(world, town);
  REQUIRE(id != kNoSettlement);
  std::vector<ObjectId> recruits;
  for (const auto& object : world.objects()) {
    if (object.state.flags.is_unit && !object.state.flags.is_hero) recruits.push_back(object.id);
  }
  for (const auto recruit : recruits) REQUIRE(garrison_enter(world, id, recruit, true));
  environment->env().write_int(EnvScope::for_player(1), "maxtrainlevel", 8);
  world.players().setup(0).ai_script = "NEURAL";

  NeuralWeights weights{};
  initialize_neural_action_weights(weights);
  constexpr auto action_output = kNeuralMapWeights + (kNeuralActionWidth + 1) * kNeuralMapHidden +
                                 (kNeuralMapHidden + 1) * kNeuralMapHidden2;
  std::fill(weights.begin() + action_output, weights.end(), 0);
  weights[action_output + 4] = 32;  // Prefer the option with more drill time.
  f.session->reforged_ai().set_neural_weights(0, weights);
  f.session->reforged_ai().tick(10000, 10000);
  CHECK(reforged_sparring_limit(world, 1, 8) == 8);
  for (const auto recruit : recruits) CHECK(f.session->reforged_ai().army_task(recruit) == ReforgedArmyTask::train);

  weights[action_output + 4] = -32;
  f.session->reforged_ai().set_neural_weights(0, weights);
  f.session->reforged_ai().tick(20000, 10000);
  CHECK(reforged_sparring_limit(world, 1, 8) == 1);
  for (const auto recruit : recruits) CHECK(f.session->reforged_ai().army_task(recruit) != ReforgedArmyTask::train);
  CHECK(environment->env().read_int(EnvScope::for_player(1), "maxtrainlevel") == 8);
}

TEST(iberian_training_requires_an_enchantress_for_both_ai_profiles) {
  for (const bool neural : {false, true}) {
    auto map = reserve_map(26);
    map.replace(map.find("Barracks"), 8, "ITownhall");
    map.insert(map.find("</mapobject>"),
        R"(<scriptobj class="IEnchantress" num="28" player="1" x="100" y="150" flags="0xA0400002" dir.x="0" dir.y="1"/>)");
    Fixture f(kCommands, map);
    auto& world = f.session->world();
    auto& ai = f.session->reforged_ai();
    auto& env = env_of(world)->env();
    const auto holders = world.spawn_settlement(0);
    SettlementInit town;
    town.kind = SettlementKind::stronghold;
    town.settlement_object = holders.settlement;
    town.holder_object = holders.holder;
    town.warehouse_object = holders.warehouse;
    town.anchor = 1;
    town.owner = 0;
    town.max_units = 100;
    town.food = town.max_food = 1000;
    const auto id = economy_of(world)->create(world, town);
    REQUIRE(id != kNoSettlement);
    constexpr ObjectId teacher = 29;
    REQUIRE(world.class_is_a(teacher, f.graph.lookup("IEnchantress")));
    for (ObjectId unit = 3; unit < teacher; ++unit) REQUIRE(garrison_enter(world, id, unit, true));
    const auto player = EnvScope::for_player(1);
    env.write_int(player, "maxtrainlevel", 8);
    if (neural) {
      world.players().setup(0).ai_script = "NEURAL";
      NeuralWeights weights{};
      initialize_neural_action_weights(weights);
      constexpr auto output = kNeuralMapWeights + (kNeuralActionWidth + 1) * kNeuralMapHidden +
                               (kNeuralMapHidden + 1) * kNeuralMapHidden2;
      std::fill(weights.begin() + output, weights.end(), 0);
      weights[output + 4] = 32;
      ai.set_neural_weights(0, weights);
    }
    ai.tick(10000, 10000);
    CHECK(reforged_sparring_limit(world, 1, 8) == 0);
    CHECK(env.read_int(EnvScope::for_building(1), "Reforged training teacher") == 1);
    for (ObjectId unit = 3; unit < teacher; ++unit) CHECK(ai.army_task(unit) != ReforgedArmyTask::train);
    REQUIRE(garrison_enter(world, id, teacher, true));
    ai.tick(20000, 10000);
    CHECK(reforged_teaching_limit(world, teacher, kNoObject) == 4);
    CHECK(env.read_int(EnvScope::for_building(1), "Reforged training teacher") == 0);
    int assigned = 0;
    for (ObjectId unit = 3; unit < teacher; ++unit) {
      if (reforged_teaching_limit(world, teacher, unit) == 4) ++assigned;
    }
    CHECK(assigned == 1);
    env.write_string(player, "Ancestral Knowledge", "researched");
    ai.tick(30000, 10000);
    CHECK(reforged_teaching_limit(world, teacher, kNoObject) == 10);
    CHECK(env.read_int(player, "maxtrainlevel") == 8);
  }
}

TEST(neural_policy_is_a_deterministic_state_dependent_reforged_profile) {
  CHECK(is_neural_ai_profile("neural"));
  CHECK(is_reforged_ai_profile("NEURAL"));
  NeuralWeights weights{};
  NeuralInputs inputs{};
  CHECK(neural_policy(weights, inputs).attack_army_size == reforged_params(2).attack_army_size);
  weights[1] = 32;
  weights[(kNeuralBaseInputs + 1) * kNeuralHidden + 1] = -32;
  inputs[0] = 64;
  CHECK(neural_policy(weights, inputs).attack_army_size == 18);
  inputs[0] = -64;
  CHECK(neural_policy(weights, inputs).attack_army_size == 50);
  initialize_neural_map_weights(weights);
  inputs[0] = 64;
  CHECK(neural_policy(weights, inputs).attack_army_size == 18);

  Fixture f;
  f.session->world().players().setup(0).ai_script = "NEURAL";
  CHECK(f.session->start_ai() == 1);
  CHECK(f.session->scheduler().live_count() == 0);
}

TEST(neural_map_rates_a_nearby_supported_village_higher) {
  NeuralWeights weights{};
  initialize_neural_map_weights(weights);
  NeuralInputs nearby{};
  nearby[8] = 4;
  nearby[9] = 20;
  nearby[14] = 48;
  auto distant = nearby;
  distant[8] = 56;
  auto threatened = nearby;
  threatened[10] = 50;
  CHECK(neural_objective(weights, nearby) > neural_objective(weights, distant));
  CHECK(neural_objective(weights, nearby) > neural_objective(weights, threatened));
}

TEST(neural_actions_prefer_clear_siege_sites_and_can_change_that_preference) {
  NeuralWeights weights{};
  initialize_neural_action_weights(weights);
  NeuralActionInputs clear{};
  clear[4] = 32;
  clear[6] = 32;
  clear[11] = 48;
  auto exposed = clear;
  exposed[4] = -32;
  exposed[2] = 24;
  CHECK(neural_action(weights, clear) > neural_action(weights, exposed));

  const auto output = kNeuralActionWeights - kNeuralMapHidden2 - 1;
  weights[output + 5] = -32;
  CHECK(neural_action(weights, exposed) > neural_action(weights, clear));
}


TEST(neural_march_preserves_legacy_models_and_compares_supply_horizons) {
  NeuralWeights w{};
  MarchEstimate far{100, 90, 60, 90, false, false};
  CHECK(neural_march(w, far) == 0);
  w[kNeuralActionWeights] = 1;
  w[kNeuralActionWeights + 4] = 32;
  CHECK(neural_march(w, far) < 0);
  CHECK(neural_march(w, {100, 25, 0, 25, true, false}) > 0);
  CHECK(neural_march(w, {300, 90, 60, 90, false, false}) > 0);
  w[kNeuralActionWeights + 4] = -32;
  CHECK(neural_march(w, far) > 0);
}

TEST(neural_smooth_scores_keep_distinct_strong_choices) {
  NeuralWeights w{};
  initialize_neural_action_weights(w);
  NeuralActionInputs x{};
  x.fill(64);
  const auto out = kNeuralActionWeights - kNeuralMapHidden2 - 1;
  w[out] = 48;
  CHECK(neural_action(w, x) == 64);
  w[kNeuralActionWeights] = 1;
  const auto preferred = neural_action(w, x);
  x[0] = -64;
  CHECK(neural_action(w, x) < preferred);
  CHECK(preferred < 64);
}

TEST(neural_strategy_and_campaign_read_the_full_feature_ranges) {
  static_assert(kPhaseOffset == 32419);
  NeuralWeights w{};
  w[kNeuralActionWeights] = 1;
  StrategicMap map{};
  map[223] = 32;
  w[kMarchWeights + 1 + 224] = 48;
  w[kMarchWeights + 1 + 225 * 96 + 1] = 48;
  w[kCampaignOffset - 49 + 1] = 48;
  CampaignInputs x{};
  x[39] = 48;
  w[kCampaignOffset + 40] = 48;
  w[kCampaignOffset + 65 * 32 + 1] = 48;
  w[kPhaseOffset - 16] = 48;
  CHECK(neural_strategy(w, map).back() == 0);
  CHECK(neural_campaign(w, x) == 0);
  w[kMarchWeights] = 1;
  CHECK(neural_strategy(w, map).back() > 0);
  map[223] = -32;
  CHECK(neural_strategy(w, map).back() < 0);
  CHECK(neural_campaign(w, x) > 0);
  x[39] = -48;
  CHECK(neural_campaign(w, x) < 0);
}

TEST(neural_company_requests_one_food_mule_and_preserves_village_reserves) {
  std::string commands(kCommands);
  commands.insert(commands.find("</commands>"),
      R"(<cmd name="follow" method="follow"><cmdtext target="Unit"/><src obj="Trader"/></cmd>)");
  Fixture f(commands, reserve_map(5, 1));
  auto& world = f.session->world();
  world.players().setup(0).ai_script = "NEURAL";
  const auto village = add_village(f, 8, 0);
  REQUIRE(village != kNoSettlement);
  world.find(8)->state.position = {1600, 100};
  REQUIRE(economy_of(world)->set_resource(village, Resource::food, 100));
  for (ObjectId soldier = 3; soldier <= 7; ++soldier) {
    REQUIRE(hero_system_of(world)->attach(world, soldier, 2));
    auto& link = feeder_of(world)->enrol(world, soldier);
    link.food = 0;
    link.max_food = 20;
    link.feeds = true;
  }
  auto& ai = f.session->reforged_ai();
  ai.set_neural_weights(0, NeuralWeights{});
  ai.tick(10000, 10000);
  const auto wagon = env_of(world)->env().read_object(EnvScope::for_building(2), "Reforged supply wagon");
  REQUIRE(wagon != kNoObject);
  REQUIRE(world.state(wagon) != nullptr);
  CHECK(world.state(wagon)->cargo == 60);
  const auto* queue = command_system(world)->find(wagon);
  REQUIRE(queue != nullptr);
  REQUIRE(queue->running() != nullptr);
  CHECK(queue->running()->verb == "follow");
  CHECK(queue->running()->object == 2);
  REQUIRE(economy_of(world)->set_resource(village, Resource::food, 100));
  ai.tick(80000, 10000);
  CHECK(economy_of(world)->find(village)->food() == 100);
}

TEST(neural_phase_and_resupply_use_elapsed_simulation_minutes) {
  NeuralWeights w{};
  w[kMarchWeights] = 2;
  w[kPhaseOffset] = 32;
  w[kPhaseOffset + 2] = -32;
  w[kMarchWeights + 1 + 225 * 96 + 1] = 48;
  w[kCampaignOffset - 49 + 1] = 48;
  StrategicMap map{};
  map[0] = 19 - 60;
  CHECK(neural_strategy(w, map).back() > 0);
  map[0] = 20 - 60;
  CHECK(neural_strategy(w, map).back() == 0);
  map[0] = 60 - 60;
  CHECK(neural_strategy(w, map).back() < 0);
  w[kSupplyOffset + 8] = 32;
  CHECK(!neural_requests_food(w, 20, 0, 1000, false, 10, 35));
  CHECK(neural_requests_food(w, 20, 0, 1000, false, 90, 35));
  CHECK(!neural_requests_food(w, 0, 0, 1000, false, 90, 35));
  CHECK(neural_requests_food(w, 30, 32, 1000, false, 10, 35));
}

TEST(neural_strategy_samples_are_scoped_bounded_and_saved) {
  Fixture fixture;
  auto& world = fixture.session->world();
  world.players().setup(0).ai_script = "NEURAL";
  auto& ai = fixture.session->reforged_ai();
  NeuralWeights w{};
  w[kNeuralActionWeights] = 1;
  w[kMarchWeights] = 1;
  ai.set_neural_weights(0, w);
  for (int i = 0; i <= 5; ++i) ai.tick(i * 30000 + 10000, 10000);
  auto& env = env_of(world)->env();
  std::vector<std::byte> data;
  env.serialize(data);
  EnvStore restored;
  REQUIRE(restored.deserialize(data).ok());
  for (int i = 1; i <= 5; ++i) {
    const auto key = "Reforged map sample " + std::to_string(i % 5);
    CHECK(restored.read_string(EnvScope::for_player(1), key).starts_with(std::to_string(i) + ","));
    CHECK(restored.read_string(EnvScope::for_player(2), key).empty());
  }
}

TEST(neural_strategy_can_overrule_a_negative_advance_to_capture_a_village) {
  for (const int mode : {0, 1, 2}) {
    Fixture f(kCommands, conquest_map(10));
    f.build_land_areas();
    auto& world = f.session->world();
    world.players().setup(0).ai_script = "NEURAL";
    REQUIRE(add_stronghold(f) != kNoSettlement);
    REQUIRE(add_village(f, 14, 1) != kNoSettlement);
    auto* heroes = hero_system_of(world);
    REQUIRE(heroes != nullptr);
    for (ObjectId id = 3; id <= 12; ++id) REQUIRE(heroes->attach(world, id, 2));
    NeuralWeights w{};
    w[kNeuralActionWeights] = 1;
    w[kNeuralActionWeights - 17] = -48; // tactical head recommends holding
    w[kNeuralMapWeights - 17] = -24;
    w[kMarchWeights] = mode > 0;
    w[kCampaignOffset + 34] = mode == 2 ? 48 : 0; // only the village channel can rescue this order
    w[kCampaignOffset + 65 * 32 + 1] = 48;
    w[kPhaseOffset - 16] = 48;
    auto& ai = f.session->reforged_ai();
    ai.set_neural_weights(0, w);
    ai.tick(10000, 10000);
    const auto* orders = command_system(world)->find(2);
    const auto* order = orders ? orders->running() : nullptr;
    CHECK((order && order->verb == "capture" && order->object == 14) == (mode == 2));
  }
}

TEST(strategic_actor_is_integer_and_neutral_until_installed) {
  PolicyHead head{};
  PolicyState state{};
  state.back() = 64;
  state.front() = -100;
  CHECK(policy_scores(head, state) == PolicyScores{});
  head[0] = 8192;
  head[2 * state.size() - 1] = 8192;
  auto scores = policy_scores(head, state);
  CHECK(scores[0] == -524288);
  CHECK(scores[1] == 524288);
  CHECK(scores[2] == 0);
}

TEST(ppo_hidden_features_are_shared_but_army_logits_are_independent) {
  PolicyHead head{};
  PolicyState state{};
  state.back() = 64;
  head[19 * state.size() - 1] = 4096;
  head[50 * state.size() + 32 * 14] = 8192;
  CHECK(policy_scores(head, state) == PolicyScores{});
  CHECK(policy_scores(head, state, true)[2] == 32 * 8192);
  head[19 * state.size() - 1] = -4096;
  CHECK(policy_scores(head, state, true)[2] == 0);
}

TEST(ppo_recall_requires_a_distant_home) {
  PolicyHead head{};
  PolicyState state{};
  state.back() = 64;
  head[17 * state.size() - 1] = 8192;
  CHECK(policy_scores(head, state, true)[4] < 0);
  state[245] = 4;
  CHECK(policy_scores(head, state, true)[4] == 524288);
  state[247] = -64;
  CHECK(policy_scores(head, state, true)[4] < 0);
  state[247] = 64;
  CHECK(policy_scores(head, state, true)[4] < 0);
}
