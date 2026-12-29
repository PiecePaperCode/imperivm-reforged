# Imperivm II campaign and multiplayer verification

## The Punic Wars

The Spanish installation's campaign starts in `Maps/2` (Senate). A native run played the localized lines and loaded `Maps/4` (Sicilia). The dialogue frame and typeface come from the installed game's conversation pack. The engine resolves available speaker portraits against the map's named objects. Dialogue advances on the audio timer.

Sicilia's `M1_MessinaAttackers` waits for `G_CartageAttackers` to empty before starting `M1_Ruler1`. In the original executable, the `ToggleFog` registration at `0x6064b8` points to `0x603410`, which posts the display command. The compatible host call flips the presentation flag. Previously the missing call stopped the sequence before its three ownership changes. In a controlled replay, clearing the authored attacker group at turn 1200 triggered the unmodified sequence. Messina and its village changed from player 1 to player 0 at turn 1321, and player 0 gained control of the allied troops. This test isolated the sequence from the battle outcome. In a second run, a normal move order sent Claudius and his army toward the attackers at turn 1400. Combat cleared the group, the sequence completed, and both settlements changed to Roman ownership at turn 3657.

The naval reinforcement sequence called another missing host function, `ReduceGroup`. The original registration at `0x4cc3cc` names the handler at `0x4cbfd0`. Its branches compute removals of two-thirds at difficulty zero, one-third at difficulty one, and zero at difficulty two. The selection loop skips heroes. After implementing the handler, the reinforcement sequence was still running after 6,500 simulation turns, through a later recapture of Messina's village by Carthage.

Direct start tests ran the first 1,200 turns of Maps 5, 7, 8 and 9. These are separate mission-start checks. In a temporary campaign copy with four return-to-Senate triggers scheduled automatically, the native app progressed through all five missions in order. The Senate's suspended session restored on each visit and the running dispatch script continued. Scipio's authored party flag in Maps/5 and the transferred `NO_Leader` binding allowed New Carthage to start without the immediate loss caused by a missing hero. This exercised map transitions while bypassing the military objectives. A full unmodified victory run remains unverified. Suspended maps are kept in memory during an adventure and the party transfer does not yet carry inventory or active effects.

## Local multiplayer

Two clients played 2,400 synchronized turns of the stock survival scenario at 400% speed. A separate temporary copy put both starting armies within attack range to exercise combat. The two clients issued four movement or attack orders across two turns, recorded a local defeat screen, and completed 405 turns with matching world and command hashes.

In a third test, both clients researched Roman Archers in a temporary copy of Four kingdoms with Roman starting positions. Both received the queue item and refused a second research attempt after completion. The clients completed 380 turns with matching world and command hashes. The runs still reported missing druid targeting script host calls, including `FindUnit2HTL`.
