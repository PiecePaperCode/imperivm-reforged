# Imperivm II overview compatibility

## Ownership artwork

Both executables reference `outlines/zoom%d/%s_%s.bmp`. Imperivm II loads the
COLOR and BLACK masks at virtual addresses `0x458c63` and `0x458c77`.
Imperivm III loads them at `0x611e10` and `0x611e24`. The draw calls
at `0x458e45` and `0x458e8d` in II and `0x610f3d` and `0x610f77`
in III put the owner-colored stroke down first and the outer stroke
second, both centered on the object. The default outer tint is black.
The originals also choose white or gray outer tints in some states.
The class property `minimap_icon_type` supplies artwork eligibility
(II code around `0x507025`, III around `0x5c2dcd`).

The installed II and III packs contain 156 and 216 masks respectively.
They use 16-bit uncompressed BMP containers with little-endian coverage
words from 0 to 4096. Reforged uses those installed masks for settlement
anchors and converts the coverage to 8-bit alpha for its compositor.
The current overlay uses the ordinary black outer tint. It still uses
Reforged's map scaling and route drawing.

## Supply orders and garrison

Both installed data packs contain the village tribute script.
`StartSupplyFood` records the destination and the village behavior sends
mules. Right-click on an overview settlement uses the same default command
dispatcher as right-click in the world. The existing route overlay reads
that destination. The original arrow rasterization and timing have not
been established.

In the native Arena of Sorrow test the right-click created a route and the
source's food fell to 99 versus 136 in a no-order control. Both destination
HUDs read 200 food at the comparison point, so this run verified dispatch but
did not independently measure deposited food.

The four II holder configurations specify a 70×78 cell, health bar Y of
0, bar width of 59, and a 9×5 gradient. The eight III holder configurations
use a 69×76 cell, bar Y of 71, and a 9×3 gradient. Reforged had used the
remaining cell height to draw the health bar. Using the gradient height
keeps the portrait visible and preserves the existing holder selection.
On Volcano, training Gaul swordsmen and selecting the town hall exposed a
swordsman portrait. Clicking it selected the stationed unit in place.

The inspected II executable has SHA-256
`ffee706f087b813692cfa3bdbb68de51f14bb6edfaaa2c8845827eaa20c98146`.
The III executable has SHA-256
`f8b9518ffe31cbbb1c2c4236426db866295ac9be4c13794537b999b05aa647f7`.

## Settlement capture

Sections 4.3 and 4.4 of the Imperivm II retail manual describe the first
arrival rule for neutral forts, villages and strongholds. Enemy structures
use the Capture order and change ownership when loyalty reaches zero.
The native arrival check uses each central building's radius plus 250 world
units from the capture script's approach margin. The exact original arrival
distance is unverified. The check skips locked settlements and settlements
with a living resident guard.

The II `UNIT_CAPTURE.VS` evaluates `GetFlags(spec_charge)` between lowering
loyalty and taunting. The original executable registers `spec_charge` as
`0x40` at `0x51be4f` and tests the unit flags in `0x519fb0`. The missing
global caused Reforged's capture coroutine to terminate at its first taunt.
In Trial of Heroes, a move past the neutral outpost transferred it at turn
48, and a separate Capture order transferred an enemy village at turn 271.

## Overview notifications

`DATA/VXNOTIFICATIONS.XML` maps settlement captures to `flag_red.rle`,
attacks to `battle.rle` or `flag_red.rle`, and starvation to `hunger.rle`.
The UI pack stores these images with pixel data embedded in each frame.
The overview uses their authored frame timing and lifetime, with the icon
drawn at its own pixel size on top of the resized map. A discovered settlement
changes its outline to the new owner’s color. Only the player who lost it
sees the temporary red capture flag. Combat notices apply to
the local player's targets. Hunger notices follow the local starving unit.

A temporary Trial of Heroes fixture transferred a village to an opposing
player, emptied a soldier's food, and posted a battle notice. The native
overview displayed all three animations. A separate dialogue fixture confirmed
that two escaped newlines put a blank line before the continue prompt.
