#pragma once
#include <cstdint>
bool ae3AchievementsEnabled() noexcept;
void ae3AchievementFrame(const uint8_t *ram, bool playable, bool loadMenu) noexcept;
