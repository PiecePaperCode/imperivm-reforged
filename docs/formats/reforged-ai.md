# Reforged AI

Reforged is an additional native computer-player profile; the shipped `.vs`
script AI remains available and is still the default. A computer seat whose
`playerdata/@AI` value is `REFORGED` is serviced by `ReforgedAi` instead of
`ai_start_players`. It reads only synchronized simulation state and uses
integer decisions, stable object iteration and the normal command/order paths,
so all lockstep peers make the same choices.

Owned villages and outposts send surplus resources to the nearest friendly
stronghold on the same landmass using the original caravan scripts. Cities
keep part of their population and queue affordable military recruits in
batches. Unoccupied neutral villages get one scout each, with up to three
scouts active at a time. Four troops remain in the city garrison when available.

A hero aims for 50 soldiers before a main offensive, subject to that hero's
capacity. The AI raises additional companies as garrison reserves grow and
limits its own military recruitment to 500 combatants per player. Idle and
separated soldiers return to their company or a friendly assembly point. The seat assesses rival military strength, settlements, and
pressure near friendly towns, then stores a campaign rival in the synchronized
player environment. Armies prioritize that rival's cities and keep fighting
after some losses. They use linked tunnels or transport ships and build
catapults outside closed gates. A nearby company with ten soldiers can start a
siege before the main offensive. The hero aims the catapult at one gate until
it breaks and then recalls its crew into the company. Garrisoned troops refill their rations at
warehouse cost, and hungry or badly wounded formations seek a stocked
stronghold on the same landmass. An adventure script's `AIStart` call is
ignored for seats assigned to Reforged.

Every 500 game milliseconds, field planning checks whether any part of a
formation has met a hostile force. The native game overlaps contact searches and rival assessments with
production. It reuses the same workers for large object animation passes
and terrain fog shading. Each pass finishes before its results are consumed.
Movement, combat, scripts and orders run in a fixed sequence.

The desktop game uses up to four threads including the main thread.
Set `IMPERIVM_THREADS` to a value from 1 to 4 to choose the count.

The difficulty selector exposes Easy, Normal and Hard. They are separate policy
presets, not aliases for the original AI's difficulty value. In a network lobby
the existing difficulty byte uses `0..2` for the original script AI and `3..5`
for Reforged Easy..Hard; no message layout change is needed. The map editor
stores the profile and level in `playerdata/@AI` and `playerdata/@difficulty`.


## Neural network

Choose **Neural network** in a scenario's computer-player dropdown or the
editor's AI profile list. Maps save it as `AI="NEURAL"`. Multiplayer lobbies
carry the profile in the existing seat difficulty byte, using value `6`.
The Linux executable includes the trained weights.

The embedded model evaluates the game state and selects strategic actions.
Scripted routines handle recruitment, supply and siege execution.
