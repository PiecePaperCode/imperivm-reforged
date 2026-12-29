# Imperivm II unit combat

The Spanish 1.02 executable examined by REA has SHA-256
`ffee706f087b813692cfa3bdbb68de51f14bb6edfaaa2c8845827eaa20c98146`.
Addresses below are virtual addresses for that executable.

## Unit stats and basic hits

- The script getters at `0x503340`, `0x5033b0`, `0x503170` and
  `0x5031e0` read minimum attack, maximum attack, slash defense and
  pierce defense from live object fields at offsets `0xc0`, `0xc4`,
  `0xcc` and `0xd0`, respectively. The stat rebuild at `0x511eab`
  populates those fields from the class. The item path at `0x512103`
  also shows that original minimum and maximum bonuses may differ.
- `DATA/CLASSES/UNIT.SC.XML` renders those values in the existing
  attack and defense slots. Attack is printed as minimum–maximum, and
  defense as slash/pierce. Both are independent of the unit's level and food slots.
- The ordinary hit path in `0x4ff8f0` selects the target's defense by damage
  type, then interpolates using integer arithmetic:
  `step = clamp(20 + attackerLevel - defenderLevel - defense, 0, 20)`
  and `base = minAttack + (maxAttack - minAttack) * step / 20`.
  This is a deterministic interpolation. `0x5ace70` supplies a class-pair
  multiplier, defaulting to 100%. The shipped `DATA/BONUS.XML` declares
  only Catapult against Building at 300%. The normal unit-hit floor in
  `DATA/CONST.INI` is 2.
- The ordinary formula gives the level-1 Gaul warrior 15 damage against
  the level-1 Gaul archer and the archer 8 against the warrior. The warrior
  has 250 health, an attack range of 6–16 and defense of 2/12. The archer
  has 140 health, an attack range of 4–16 and defense of 2/0.

Reforged derives the shown range from class data and applies its current
shared attack modifier to both endpoints. Per-endpoint item bonuses,
the original special-effect branches, siege,
and per-animation attack timing still require separate comparison.

## Reproducing the fixture

Open the blank editor map, place a player-1 Gaul warrior and a player-2
Gaul archer about 100 world units apart on clear ground, and save the
scenario. Run it with the editor's Test button or pass the saved scenario
to `imrun` with `IMRUN_OBJECTS=GSwordsman,GArcher IMRUN_DEATHS=1`.
Select the warrior during the playtest to check the attack and defense
slots. The synthetic core test covers the base damage in both directions
and verifies the lower and upper bounds of the interpolation.

## Cavalry specialties

The class reader at `0x005d7f13` maps the entries in the `speciality` table
at `0x0076fcec` to bits. II's `combat skill` adds the same-target attack
count to effective level on either side of a blow (`0x004ffd83` and
`0x004ffd9e`). Changing targets clears that count at `0x00515150`.
`charge` adds 700% on the first attack or after a gap strictly greater
than 8,000 ms, and `full armor` reduces damage by 8 after charge and
before the two-point floor (`0x004ffffd–0x00500069`, `DATA/CONST.INI`).
These rules use no stamina. Reforged uses its existing same-target counter
and attack clock for them.

Against each other at level 1 on ordinary ground, a Numidian rider
(`CNumidianRider`) has 420 health and deals 37 pierce damage against an
Iberian cavalry unit (`ICavalry`). The Iberian has 200 health and deals
176 slash damage on its opening charge, then 22 per ordinary hit before
the Numidian's same-target count increases its effective defense. These
are per-hit calculator results. Formation geometry and attack timing
still affect how many of those hits each side can deliver.

The native flat-ground duel started 150 world units apart at level 1.
The Numidian landed first for 37 damage. Its first attack raised its
effective defense by one point, so the Iberian's opening charge dealt
168 damage instead of 176. In a separate 12-versus-12 formation with
80 world units between columns and 72 between rows, ten Numidian riders
survived and all twelve Iberians died. These are native simulation
results. The original executable was used to check the damage rules,
and the exact formation fixture has not been run through it.

## Penetrating and spread damage

The II calculator ignores the defender's slash or pierce defense if the
attacker carries `penetrating` (`0x004ffd34`), while retaining the level
comparison. The `spread damage` branch at `0x004fff65` subtracts a
fraction of the base hit proportional to the defender's missing health.
With the shipped `SpreadPerc=20`, a half-health defender takes a
40% reduction, with the reduction rounded down. This step precedes
charge, full armor and the two-point damage floor.

## Sparring and garrison recovery

The level table at `0x00510440` starts at zero and divides each cumulative
threshold by 100. With the shipped `ExpB=180`, level 4 requires five
experience. The sparring path at `0x00515577–0x00515610` requires both
participants to have the training flag before awarding experience. Damage
uses the II attack range and leaves at least a tenth of the partner's
maximum health. A swing earns the difference between the two truncated
health fractions. Each fraction scales the partner's health before or
after the hit by the experience available in the attacker's
`MaxTrain1Level` band. A hit can do damage without granting experience.

The Imperivm II 1.02 health pass at `0x005b1780` adds `HealthDecrease` to a fed
unit in the field and multiplies it by `HealthInHolderFactor` in a holder.
The bundled constants give 5 HP in the field or 20 HP in a holder every
five game seconds, capped at maximum health. The starvation branch subtracts
the same base amount and clamps at the configured floor. The REA
decompilation is `ev_987946d389f8acf1ad867d75a79d6b70a10a455bda0885b552032c2886ee7926`.
