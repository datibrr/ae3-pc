#include "ae3_achievements.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <rl_achievements.h>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace
{
using Table = std::unordered_map<std::string_view, uint32_t>;
using Events = std::unordered_set<std::string>;
constexpr uint32_t size = 0x2000000;
bool valid(uint32_t p, uint32_t n)
{
    return p >= 0x100000 && p <= size - n;
}

// PAL SCES-53642. Only read one completed game-loop snapshot, never keep guest pointers.
struct Snapshot
{
    const uint8_t *ram;
    uint32_t word(uint32_t a) const
    {
        uint32_t x;
        std::memcpy(&x, ram + a, 4);
        return x;
    }
    std::string_view key(uint32_t a) const
    {
        auto s = reinterpret_cast<const char *>(ram + a);
        auto end = static_cast<const char *>(std::memchr(s, 0, 32));
        return end ? std::string_view(s, end - s) : std::string_view();
    }
    bool table(uint32_t base, uint32_t bytes, Table &out) const
    {
        if (!valid(base, 512))
            return false;
        for (unsigned i = 0; i < 128; ++i)
        {
            for (auto node = word(base + i * 4); node; node = word(node + 36))
            {
                if (!valid(node, 40) || !valid(word(node + 32), bytes) || out.size() >= 4096)
                    return false;
                if (!out.emplace(key(node), word(node + 32)).second)
                    return false;
            }
        }
        return true;
    }

    bool evaluate(Events &events) const
    {
        auto store = word(0x73fc10), stages = word(0x692398);
        if (!valid(store, 8) || !valid(stages, 34 * 64) || word(0x69239c) != 34)
            return false;
        Table integers, strings, monkeys;
        if (!table(word(store), 4, integers) || !table(word(store + 4), 32, strings) ||
            !table(word(0x72d850), 8, monkeys) || !strings.contains("stage_progress"))
            return false;
        auto get = [&](std::string_view k) {
            auto it = integers.find(k);
            return it == integers.end() ? 0u : word(it->second);
        };
        auto stage = key(strings.at("stage_progress"));
        bool second = stage == "round2";
        int frontier = -1;
        for (int i = 5; i <= 33; ++i)
            if (key(stages + i * 64) == stage)
                frontier = i;
        if (!second && frontier < 5)
            return false;
        auto caught = [&](int id) { return ram[0x649d9c + id] != 0; };
        auto grant = [&](bool ok, const char *event) {
            if (ok)
                events.emplace(event);
        };
        // Same stage groups, medal thresholds and integer truncation as PAL 221c80.
        int regular = 0, captured = 0, secret = 0, levels = 0, bosses = 0, medals = 0, clips = 0;
        for (int i = 5; i <= 33; ++i)
        {
            uint32_t a = stages + i * 64;
            std::string name(key(a));
            if (name.empty())
                return false;
            if (i >= 6)
            {
                auto time = get("trial_" + name);
                if (time)
                    for (int offset : {48, 52, 56})
                        medals += time <= word(a + offset);
            }
            if (i >= 32)
                continue;
            bool boss = name.starts_with("boss");
            int count = 0, done = 0;
            if (monkeys.contains(name))
            {
                auto row = monkeys.at(name);
                auto n = word(row + 4), list = word(row);
                if (!n || n > 64 || !valid(list, n * 48))
                    return false;
                for (uint32_t j = 0; j < n; ++j)
                {
                    auto id = word(list + j * 48 + 32), type = word(list + j * 48 + 40);
                    if (id > 528 || !id || type > 9)
                        return false;
                    if (type >= 2)
                    {
                        if (get("secret_monkey_" + std::to_string(type - 2)) && caught(id))
                            ++secret;
                    }
                    else
                    {
                        ++count;
                        done += caught(id);
                    }
                }
            }
            else if (name != "boss6")
                return false;
            if (boss)
                bosses += second ? done == count : i < frontier;
            else
            {
                regular += count;
                captured += done;
                levels += second ? done == count : i < frontier;
                if (i > 5)
                {
                    clips += get("conte_" + name) != 0;
                    grant(count && done == count, "stage_complete");
                }
            }
        }
        if (regular != 434 || secret > 8)
            return false;
        int shop = 0;
        auto owned = [&](int i) { return ram[0x649fd6 + i] != 0; };
        for (int i = 0; i < 256; ++i)
            if (i != 229 && owned(i))
                ++shop;
        int story = second ? 29 + levels * 10 / 21 + bosses * 3 / 6 + 3 * caught(362)
                           : levels * 20 / 21 + bosses * 6 / 6;
        int percent = story + captured * 35 / 434 + shop * 10 / 255 + medals * 10 / 84;
        int total = captured + secret;
        grant(total >= 1, "first_catch");
        for (int n : {25, 50, 100, 200, 300, 400, 442})
            if (total >= n)
                events.emplace("caught_" + std::to_string(n));
        for (int n : {25, 50, 75, 90, 100})
            if (percent >= n)
                events.emplace("progress_" + std::to_string(n));
        // 0029dba8 counts unlocked Morph lessons. Slot zero is the default outfit.
        int morphs = 0;
        for (int i = 1; i <= 7; ++i)
            morphs += word(0x649cec + 4 * i) == 2;
        grant(morphs > 0, "first_morph");
        grant(morphs == 7, "all_morphs");
        grant(second, "first_ending");
        grant(second && caught(362) && get("demo_s015a_c"), "true_ending");
        grant(second || frontier > 6, "seaside_clear");
        constexpr const char *bossNames[] = {"boss_white", "boss_blue", "boss_yellow", "boss_pink",
                                             "boss_red"};
        constexpr int positions[] = {9, 14, 18, 23, 27};
        for (int n = 0; n < 5; ++n)
        {
            grant(second || frontier > positions[n], bossNames[n]);
            grant(second && caught(356 + n), "second_boss");
        }
        grant(captured == 434, "all_regular");
        grant(secret == 8, "all_secrets");
        grant(secret > 0, "special_guest");
        grant(caught(517) && caught(518) && caught(519), "pipotron_trio");
        // Fortune menu 1f40a4 resolves each of its 12 birthdays to the first monkey-book entry.
        constexpr int signs[] = {169, 32, 317, 206, 22, 16, 238, 170, 141, 11, 177, 122};
        grant(std::all_of(std::begin(signs), std::end(signs), caught), "zodiac_complete");
        grant(clips > 0, "first_clip");
        grant(clips == 20, "all_clips");
        grant(get("cinema_phase") == 1, "studio_unlocked");
        grant(word(0x649ce8) == 0x44898000, "max_morph_capacity"); // 1100.0f
        grant(shop == 255, "all_completion_items");
        auto group = [&](int start, int end, const char *event) {
            for (int i = start; i < end; ++i)
                if (!owned(i))
                    return;
            events.emplace(event);
        };
        group(0, 30, "all_teleborg_cards");
        group(110, 130, "all_hint_books");
        group(130, 133, "all_rc_bodies");
        group(133, 136, "all_minigames");
        group(136, 156, "all_scene_books");
        group(156, 176, "all_diaries");
        group(176, 226, "all_music_cds");
        group(226, 229, "all_dance_tracks");
        grant(shop > 0, "first_collectible");
        return true;
    }
};

struct Session
{
    Events sent;
    unsigned frames = 0;
    bool baselinePending = true;
    Session()
    {
        constexpr size_t capacity = 48; // Includes the terminator in the SDK version field.
#ifdef _WIN32
        char version[capacity]{};
        size_t length = 0;
        if (getenv_s(&length, version, sizeof(version), "AE3_RELEASE_VERSION") != 0)
            version[0] = '\0';
#else
        const char *version = std::getenv("AE3_RELEASE_VERSION");
        if (version && std::strlen(version) >= capacity)
            version = nullptr;
#endif
        rl_ach_set_info("ae3-pc", version);
        rl_ach_init("", nullptr, nullptr);
    }
    ~Session()
    {
        rl_ach_shutdown();
    }
};
} // namespace

bool ae3AchievementsEnabled() noexcept
{
    static const bool enabled = []() {
        size_t n = 0;
        getenv_s(&n, nullptr, 0, "RL_SESSION");
        if (!n)
            getenv_s(&n, nullptr, 0, "RL_ACH_TEST");
        return n > 1;
    }();
    return enabled;
}

void ae3AchievementFrame(const uint8_t *ram, bool playable, bool loadMenu) noexcept
{
    try
    {
        static Session s;
        rl_ach_frame();
        // The title's load dialog marks a possible slot change. A cutscene
        // or stage transition can also hide the character for several seconds.
        if (loadMenu)
            s.baselinePending = true;
        if (!playable || loadMenu)
        {
            s.frames = 0;
            return;
        }
        if (++s.frames % 25)
            return;
        Events e;
        if (!Snapshot{ram}.evaluate(e))
            return;
        const bool earlier = s.baselinePending;
        bool notified = false;
        for (auto &name : e)
            if (s.sent.insert(name).second)
            {
                if (earlier)
                {
                    if (!notified)
                        rl_ach_save_loaded();
                    notified = true;
                    rl_ach_event_earlier(name.c_str());
                }
                else
                    rl_ach_event(name.c_str());
            }
        s.baselinePending = false;
    }
    catch (...)
    {
        // Optional telemetry must never affect guest execution.
    }
}
