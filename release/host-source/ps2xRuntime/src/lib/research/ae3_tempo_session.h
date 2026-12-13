#pragma once

#include <array>
#include <atomic>
#include <cerrno>
#include <cfenv>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <locale>
#include <memory>
#include <ostream>
#include <sstream>
#include <stdexcept>
#include <streambuf>
#include <string>
#include <system_error>
#include <vector>

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86)) || defined(__SSE__)
#include <immintrin.h>
#define AE3_TEMPO_HAS_MXCSR 1
#endif

#if defined(_WIN32)
// The two exact Win32 declarations avoid windows.h's guest-constant macros.
extern "C" __declspec(dllimport) unsigned long __stdcall GetLastError();
extern "C" __declspec(dllimport) void __stdcall SetLastError(unsigned long);
#endif

namespace ae3::research
{
class TempoObserverEnvironment
{
public:
    TempoObserverEnvironment()
    {
#if defined(_WIN32)
        m_lastError = GetLastError();
#endif
        m_errno = errno;
#if defined(AE3_TEMPO_HAS_MXCSR)
        m_mxcsr = _mm_getcsr();
#endif
        if (std::fegetenv(&m_environment) != 0)
        {
#if defined(AE3_TEMPO_HAS_MXCSR)
            _mm_setcsr(m_mxcsr);
#endif
            errno = m_errno;
#if defined(_WIN32)
            SetLastError(m_lastError);
#endif
            throw std::runtime_error("Cannot preserve tempo observer floating-point environment");
        }
    }
    ~TempoObserverEnvironment()
    {
        std::fesetenv(&m_environment);
#if defined(AE3_TEMPO_HAS_MXCSR)
        _mm_setcsr(m_mxcsr);
#endif
        errno = m_errno;
#if defined(_WIN32)
        SetLastError(m_lastError);
#endif
    }
    TempoObserverEnvironment(const TempoObserverEnvironment &) = delete;
    TempoObserverEnvironment &operator=(const TempoObserverEnvironment &) = delete;

private:
    int m_errno = 0;
    std::fenv_t m_environment{};
#if defined(AE3_TEMPO_HAS_MXCSR)
    unsigned m_mxcsr = 0;
#endif
#if defined(_WIN32)
    unsigned long m_lastError = 0;
#endif
};

struct TempoPlayerRecord
{
    uint64_t tick = 0;
    // Known, Guard, Area0, Area1, Disabled47d, then raw X/Y/Z/W bits.
    std::array<uint32_t, 9> values{};

    bool valid() const noexcept
    {
        return values[0] == 1u && values[1] == 0u && values[2] == 0x76617274u &&
               values[3] == 0x615f6c65u && values[4] == 0u;
    }
};

// Forward every write to the real file buffer, refusing an oversized .obs
// before additional bytes reach disk. The existing comparator has this cap.
class TempoLimitedBuffer final : public std::streambuf
{
public:
    static constexpr uint64_t maximumBytes = 256ull * 1024ull * 1024ull;
    explicit TempoLimitedBuffer(std::streambuf *destination, uint64_t limit = maximumBytes)
        : m_destination(destination), m_limit(limit) {}

protected:
    std::streamsize xsputn(const char *data, std::streamsize size) override
    {
        if (size < 0 || static_cast<uint64_t>(size) > m_limit - m_written)
            return 0;
        const auto actual = m_destination->sputn(data, size);
        if (actual > 0) m_written += static_cast<uint64_t>(actual);
        return actual;
    }
    int_type overflow(int_type value) override
    {
        if (traits_type::eq_int_type(value, traits_type::eof()))
            return traits_type::not_eof(value);
        const auto character = traits_type::to_char_type(value);
        return xsputn(&character, 1) == 1 ? value : traits_type::eof();
    }
    int sync() override { return m_destination->pubsync(); }

private:
    std::streambuf *m_destination;
    uint64_t m_limit;
    uint64_t m_written = 0;
};

struct TempoSession
{
    struct File { std::string name; uint64_t bytes; };
    struct Checkpoint
    {
        uint64_t tick = 0;
        TempoPlayerRecord player;
        std::vector<File> files;
    };

    std::filesystem::path root;
    uint64_t t0 = 0;
    uint64_t step = 3000;
    bool pilot = false;
    bool stopAfterLast = false;
    bool stopAfterLastIssued = false;
    bool finished = false;
    std::array<uint64_t, 3> targets{};
    size_t nextCheckpoint = 0;
    std::vector<TempoPlayerRecord> players;
    std::array<Checkpoint, 3> checkpoints{};
    std::string failure;

private:
    std::atomic<bool> m_completed{false};

public:
    bool completed() const noexcept { return m_completed.load(std::memory_order_acquire); }

    static uint64_t decimal(const char *text, const char *name, uint64_t maximum)
    {
        if (!text || !*text)
            throw std::runtime_error(std::string(name) + " requires an explicit positive decimal value");
        const auto end = text + std::strlen(text);
        uint64_t value = 0;
        const auto result = std::from_chars(text, end, value, 10);
        if (result.ec != std::errc{} || result.ptr != end || value == 0 || value > maximum)
            throw std::runtime_error(std::string(name) + " is invalid, zero or overflowing");
        return value;
    }

    static void requireAbsent(const std::filesystem::path &path)
    {
        std::error_code error;
        const auto status = std::filesystem::symlink_status(path, error);
        if ((error && error != std::errc::no_such_file_or_directory) ||
            (!error && status.type() != std::filesystem::file_type::not_found))
            throw std::runtime_error("Tempo output is not a fresh path: " + path.string());
    }

    static std::unique_ptr<TempoSession> configure(const char *flag, const char *start, const char *pilotStep,
                                                   const char *stop, bool pal50, const std::filesystem::path &hostRoot)
    {
        if (!flag || std::strcmp(flag, "1") != 0)
            return {};
        if (!pal50 || hostRoot.empty() || !hostRoot.is_absolute() ||
            !std::filesystem::is_directory(std::filesystem::symlink_status(hostRoot)))
            throw std::runtime_error("Tempo session requires PAL50 and an absolute private host directory");
        auto session = std::make_unique<TempoSession>();
        if (pilotStep)
        {
            session->pilot = true;
            session->step = decimal(pilotStep, "PS2X_RESEARCH_TEMPO_PILOT_STEP", 2999u);
        }
        session->t0 = decimal(start, "PS2X_RESEARCH_TEMPO_T0", UINT64_MAX - session->step * 2u);
        if (stop && std::strcmp(stop, "0") != 0 && std::strcmp(stop, "1") != 0)
            throw std::runtime_error("PS2X_RESEARCH_TEMPO_STOP_AFTER_LAST must be 0 or 1");
        session->stopAfterLast = stop && std::strcmp(stop, "1") == 0;
        session->targets = {session->t0, session->t0 + session->step, session->t0 + session->step * 2u};
        // The complete production interval is 6001 fields; no hot allocation.
        session->players.reserve(static_cast<size_t>(session->step * 2u + 1u));
        session->root = hostRoot / "tempo_checkpoints";
        requireAbsent(session->root);
        if (!std::filesystem::create_directory(session->root))
            throw std::runtime_error("Cannot create fresh tempo checkpoint root");
        return session;
    }

    void appendPlayer(const TempoPlayerRecord &record)
    {
        if (players.size() >= static_cast<size_t>(step * 2u + 1u) || record.tick != t0 + players.size())
            throw std::runtime_error("Tempo player tape expected tick " + std::to_string(t0 + players.size()) +
                                     " but received " + std::to_string(record.tick) + " or exceeded capacity");
        players.push_back(record);
        if (!record.valid())
            throw std::runtime_error("Tempo measurement lost known travel_a player or unrestricted control at tick " + std::to_string(record.tick));
    }

    static File writeFile(const std::filesystem::path &directory, const char *name,
                          const std::function<void(std::ostream &)> &write)
    {
        const auto path = directory / name;
        requireAbsent(path);
        std::ofstream file(path, std::ios::binary);
        if (!file) throw std::runtime_error("Cannot open tempo output " + path.string());
        TempoLimitedBuffer buffer(file.rdbuf());
        std::ostream bounded(&buffer);
        bounded.imbue(std::locale::classic());
        write(bounded);
        bounded.flush();
        if (!bounded) throw std::runtime_error("Tempo file write failed or exceeded 256 MiB: " + path.string());
        file.close();
        if (!file) throw std::runtime_error("Cannot close tempo output " + path.string());
        return File{name, std::filesystem::file_size(path)};
    }

    static void jsonString(std::ostream &output, const std::string &value)
    {
        output.put('"');
        static constexpr char hex[] = "0123456789abcdef";
        for (const unsigned char character : value)
        {
            if (character == '"' || character == '\\') output << '\\' << static_cast<char>(character);
            else if (character < 0x20u || character >= 0x80u)
                output << "\\u00" << hex[character >> 4u] << hex[character & 15u];
            else output.put(static_cast<char>(character));
        }
        output.put('"');
    }

    void finish(bool runFailed)
    {
        m_completed.store(false, std::memory_order_release);
        if (finished) throw std::logic_error("Tempo session already finalized");
        const auto playerFile = writeFile(root, "player_records.csv", [&](std::ostream &output)
        {
            output << "tick,known,guard,area0,area1,disabled47d,x_bits,y_bits,z_bits,w_bits\n";
            for (const auto &record : players)
            {
                output << record.tick;
                for (const auto value : record.values) output << ',' << value;
                output << '\n';
            }
        });
        bool complete = !runFailed && failure.empty() && nextCheckpoint == targets.size() &&
                        players.size() == static_cast<size_t>(step * 2u + 1u);
        for (size_t index = 0; index < checkpoints.size(); ++index)
            complete = complete && checkpoints[index].tick == targets[index] &&
                       checkpoints[index].player.valid() && checkpoints[index].files.size() == 11u;
        const std::string error = !failure.empty() ? failure : complete ? "" : runFailed
            ? "Guest executor failed; checkpoint session not accepted"
            : "Session did not reach every required guest tick/checkpoint";
        writeFile(root, "manifest.json", [&](std::ostream &output)
        {
            output << "{\"schema\":1,\"complete\":" << (complete ? "true" : "false")
                   << ",\"phase\":\"after_game_thread_join\",\"pilot\":" << (pilot ? "true" : "false")
                   << ",\"t0\":" << t0 << ",\"step\":" << step
                   << ",\"production_step\":3000,\"stop_after_last_requested\":" << (stopAfterLast ? "true" : "false")
                   << ",\"stop_after_last_issued\":" << (stopAfterLastIssued ? "true" : "false")
                   << ",\"expected_elf_sha256\":\"aad6ae764e5ed8a2ff5bfcb54f217a39f588a74596319de48aa2c053ae96bf5f\""
                   << ",\"player_raw_fields\":[\"known\",\"guard\",\"area0\",\"area1\",\"disabled47d\",\"x_bits\",\"y_bits\",\"z_bits\",\"w_bits\"]"
                   << ",\"player_capacity\":" << step * 2u + 1u << ",\"player_records\":" << players.size()
                   << ",\"player_file\":{\"name\":\"player_records.csv\",\"bytes\":"
                   << playerFile.bytes << "},\"checkpoints\":[";
            for (size_t index = 0; index < nextCheckpoint; ++index)
            {
                if (index) output << ',';
                const auto &checkpoint = checkpoints[index];
                output << "{\"tick\":" << checkpoint.tick << ",\"directory\":\"tick_" << checkpoint.tick
                       << "\",\"player_raw\":[";
                for (size_t field = 0; field < checkpoint.player.values.size(); ++field)
                {
                    if (field) output << ',';
                    output << checkpoint.player.values[field];
                }
                output << "],\"files\":[";
                for (size_t file = 0; file < checkpoint.files.size(); ++file)
                {
                    if (file) output << ',';
                    output << "{\"name\":";
                    jsonString(output, checkpoint.files[file].name);
                    output << ",\"bytes\":" << checkpoint.files[file].bytes << '}';
                }
                output << "]}";
            }
            output << "],\"error\":";
            jsonString(output, error);
            output << ",\"coverage\":{\"opaque_captures\":false,\"host_pacing_deadlines\":false,\"gs_vram\":false,"
                      "\"remaining_ee_devices\":false,\"iop_hle_private_state\":false},\"content_hashes\":\"offline\"}\n";
        });
        finished = true;
        // Publish only after the player tape and final manifest both closed.
        // Unrelated cooperative stop requests never enter this success path.
        if (complete && stopAfterLast && stopAfterLastIssued)
            m_completed.store(true, std::memory_order_release);
        if (!complete && !runFailed)
            throw std::runtime_error("Tempo measurement incomplete; see tempo_checkpoints/manifest.json");
    }
};
} // namespace ae3::research

#undef AE3_TEMPO_HAS_MXCSR
