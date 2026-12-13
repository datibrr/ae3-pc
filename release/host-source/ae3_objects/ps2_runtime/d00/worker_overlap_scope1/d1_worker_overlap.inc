namespace d1_batch
{
    using Owner = ae3::research::Vu1GifOwner;
    using ae3::research::d1::MscalBinding;
    using ae3::research::d1::Vu1Completion;
    using Clock = std::chrono::steady_clock;

    struct FieldWindow
    {
        uint64_t first = 0u;
        uint64_t end = 0u;

        bool contains(uint64_t field) const noexcept { return first <= field && field < end; }
    };

    FieldWindow parseWindow(const char* setting)
    {
        if (!setting)
            return {};
        const std::string_view value(setting);
        const size_t separator = value.find(':');
        if (separator != std::string_view::npos)
        {
            FieldWindow result;
            const char* first = value.data();
            const char* middle = first + separator;
            const char* end = first + value.size();
            const auto startField = std::from_chars(first, middle, result.first);
            const auto endField = std::from_chars(middle + 1, end, result.end);
            if (startField.ec == std::errc{} && startField.ptr == middle && endField.ec == std::errc{}
                && endField.ptr == end && result.first > 0u && result.end > result.first)
                return result;
        }
        throw std::invalid_argument("D1 overlap window requires positive start:end fields");
    }

    class PrefixWorker
    {
    public:
        PrefixWorker(PS2Memory& memory, VU1Interpreter& vu1, GS& gs, bool trace)
            : m_memory(memory), m_vu1(vu1), m_gs(gs), m_trace(trace),
              m_owner([this](Owner::Command& job) { execute(job); }, 1u, 8u * 1024u * 1024u)
        {
        }

        bool pending() const noexcept { return m_sequence != 0u; }
        uint32_t vuFbrst() const noexcept { return m_kick.fbrst; }

        void offer(std::vector<uint8_t>& bytes, uint32_t size, VIFRegisters& registers, bool finalDbf,
                   Owner::GuestStamp stamp, uint64_t field)
        {
            if (pending())
                throw std::logic_error("D1 job submitted before its previous fence");
            m_registers = registers;
            m_liveRegisters = &registers;
            m_finalDbf = finalDbf;
            m_kick = stamp;
            m_field = field;
            m_completion.reset();
            Owner::Command command;
            command.kind = Owner::Kind::VifData;
            command.stamp = stamp;
            command.value = size;
            command.bytes = std::move(bytes);
            if (m_trace)
                m_submittedAt = Clock::now();
            m_sequence = m_owner.native(std::move(command));
        }

        Vu1Completion finish(Fence boundary)
        {
            const auto waiting = m_trace ? Clock::now() : Clock::time_point{};
            m_owner.fenceThrough(m_sequence);
            const auto ready = m_trace ? Clock::now() : Clock::time_point{};
            m_sequence = 0u;
            recyclePrefixBuffer(m_returnedBuffer);
            ps2x::research::vu1::invalidateVu1WriteMask(&m_memory, m_memory.getVU1Data());
            if (!m_completion || m_completion->vpuStatus != 0u)
                throw std::logic_error("D1 worker did not reproduce the published idle VPU state");
            // STAT/ERR/MARK are the EE-owned values. STC may have acknowledged
            // the published MARK while the private parser was still running.
            m_registers.stat = m_liveRegisters->stat;
            m_registers.err = m_liveRegisters->err;
            m_registers.mark = m_liveRegisters->mark;
            *m_liveRegisters = m_registers;
            m_liveRegisters = nullptr;
            if (m_trace)
            {
                const auto micros = [](auto span)
                {
                    return static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(span).count());
                };
                std::fprintf(stderr, "[d1-worker-overlap] %llu %u %lld %lld %lld\n",
                             static_cast<unsigned long long>(m_field), static_cast<unsigned>(boundary),
                             micros(waiting - m_submittedAt), micros(ready - waiting), micros(m_workEnd - m_workStart));
            }
            return *m_completion;
        }

    private:
        void execute(Owner::Command& command)
        {
            if (!m_owner.isWorkerThread() || command.kind != Owner::Kind::VifData
                || command.value == 0u || command.value > command.bytes.size())
                throw std::logic_error("Invalid owned D1 VIF1 prefix");
            if (m_trace)
                m_workStart = Clock::now();
            ps2x::research::vu1::invalidateVu1WriteMask(&m_memory, m_memory.getVU1Data());
            const auto& stamp = command.stamp;
            MscalBinding mscal(m_vu1, m_memory, m_gs, {stamp.eeCycle, stamp.eePc, stamp.fbrst});
            runVifPrefix(m_memory, command.bytes.data(), command.value, m_registers, m_finalDbf,
                         [](void* context, uint32_t pc, uint32_t top, uint32_t itop)
                         {
                             static_cast<MscalBinding*>(context)->start(pc, top, itop);
                         }, &mscal);
            m_completion = mscal.lastCompleted();
            m_returnedBuffer.swap(command.bytes);
            if (m_trace)
                m_workEnd = Clock::now();
        }

        PS2Memory& m_memory;
        VU1Interpreter& m_vu1;
        GS& m_gs;
        const bool m_trace;
        VIFRegisters m_registers{};
        VIFRegisters* m_liveRegisters = nullptr;
        bool m_finalDbf = false;
        Owner::GuestStamp m_kick{};
        uint64_t m_sequence = 0u;
        uint64_t m_field = 0u;
        Clock::time_point m_submittedAt{};
        Clock::time_point m_workStart{};
        Clock::time_point m_workEnd{};
        std::optional<Vu1Completion> m_completion;
        std::vector<uint8_t> m_returnedBuffer;
        Owner m_owner;
    };

    struct Hooks
    {
        PS2Runtime& runtime;
        PrefixWorker* worker;
        FieldWindow window;
        std::function<bool(PS2Memory&, std::vector<uint8_t>&, uint32_t, VIFRegisters&, bool, uint64_t)> offer;
        std::function<void(Fence)> finish;
    };

    thread_local const Hooks* hooks = nullptr;

    class HookScope
    {
    public:
        explicit HookScope(const Hooks& active) noexcept { hooks = &active; }
        ~HookScope() { hooks = nullptr; }
        HookScope(const HookScope&) = delete;
        HookScope& operator=(const HookScope&) = delete;
    };

    bool tryOfferPrefix(PS2Memory& memory, std::vector<uint8_t>& bytes, uint32_t prefix,
                        VIFRegisters& registers, bool finalDbf, uint64_t field)
    {
        return windowEnabled(field) && hooks->offer(memory, bytes, prefix, registers, finalDbf, field);
    }

    bool windowEnabled(uint64_t field) noexcept
    {
        return hooks && hooks->worker && hooks->window.contains(field);
    }

    void finishPrefix(Fence boundary)
    {
        if (prefixOutstanding())
            hooks->finish(boundary);
    }

    bool prefixOutstanding() noexcept
    {
        return hooks && hooks->worker && hooks->worker->pending();
    }
}

bool ps2xD1ReadVu1ControlShadow(const PS2Runtime& runtime, uint32_t reg, uint32_t& value) noexcept
{
    if (!d1_batch::prefixOutstanding() || &d1_batch::hooks->runtime != &runtime)
        return false;
    value = reg == 28u ? d1_batch::hooks->worker->vuFbrst() : 0u;
    return reg == 28u || reg == 29u;
}

void ps2xD1FenceBeforeVu1FbrstWrite(PS2Runtime& runtime, R5900Context&)
{
    if (d1_batch::prefixOutstanding() && &d1_batch::hooks->runtime == &runtime)
        d1_batch::finishPrefix(d1_batch::Fence::VuFbrst);
}

