// The minimap (gameplay.minimap, M toggles it): a round map in the top-right corner of the game picture, turning with the
// camera, showing the walkable floor around the player (the level's navigation meshes), the player and the objectives the
// HUD marks. No enemies or pickups.
#pragma once

#include <cstdint>

namespace host::minimap
{
// Game Thread, every engine tick: read the player, the objective marks and (when the loaded levels change) the
// navigation meshes.
void GameTick(uint32_t engine);
// The overlay's frame (the presenting thread): draw it when it is on and the game is in plain gameplay.
void Draw();
// M: turn it on or off (saved).
void Toggle();
bool Enabled();
} // namespace host::minimap
