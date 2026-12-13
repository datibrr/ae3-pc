#include "module_factories.h"
#if PS2X_STRICT_UNIMPLEMENTED
#include "ps2x/iop/research_failure.h"
#include <sstream>
#endif

#include <array>
#include <cstdint>

namespace ps2x::iop::detail
{
    namespace
    {
        constexpr uint32_t kLibSdSid = 0x80000701u;

        class LibSdService final : public IopService
        {
        public:
            explicit LibSdService(IopHost &host)
                : m_host(host)
            {
            }

            [[nodiscard]] std::string_view name() const override
            {
                return "libsd";
            }

            [[nodiscard]] std::span<const uint32_t> sids() const override
            {
                return kSids;
            }

            [[nodiscard]] std::span<const std::string_view> moduleAliases() const override
            {
                return kModuleAliases;
            }

            void reset() override
            {
            }

            [[nodiscard]] RpcResult handleRpc(const RpcRequest &request) override
            {
                if (request.sid != kLibSdSid)
                {
                    return {};
                }

#if PS2X_STRICT_UNIMPLEMENTED
                // No original RPC contract is admitted for this heuristic HLE fallback.
                std::ostringstream message;
                message << "LIBSD HLE unverified RPC sid=0x" << std::hex << request.sid
                        << " fno=0x" << request.function
                        << " send_address=0x" << request.send.address
                        << " receive_address=0x" << request.receive.address
                        << " send_size=" << std::dec << request.send.size
                        << " receive_size=" << request.receive.size;
                throw research::UnimplementedService(message.str());
#endif

                m_host.audioCommand(request.sid,
                                    request.function,
                                    request.send,
                                    request.receive);

                RpcResult result;
                result.handled = true;
                result.resultAddress = request.receive.address;
                return result;
            }

        private:
            inline static constexpr std::array<uint32_t, 1> kSids{kLibSdSid};
            inline static constexpr std::array<std::string_view, 1> kModuleAliases{"libsd"};

            IopHost &m_host;
        };
    }

    std::unique_ptr<IopService> createLibSdService(IopHost &host)
    {
        return std::make_unique<LibSdService>(host);
    }
}
