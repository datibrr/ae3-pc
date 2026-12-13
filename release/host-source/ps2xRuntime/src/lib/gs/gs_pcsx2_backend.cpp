// SPDX-License-Identifier: GPL-3.0-or-later
#include "gs_pcsx2_backend.h"
#include "gs_privileged_snapshot.h"
#include "gs_worker_backend.h"
#include "gs_gif_bridge.h"
#include "gs_module_api.h"
#include "ps2x/iop/research_failure.h"
#include <algorithm>
#include <array>
#include <cfenv>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <immintrin.h>
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace
{
    constexpr uint32_t memoryBytes=4194304;
    struct HostScope
    {
        DWORD lastError=GetLastError();
        int error=errno;
        unsigned mxcsr=_mm_getcsr();
        std::fenv_t floating{};
        HostScope()
        {
            if (std::fegetenv(&floating)!=0)
                throw std::runtime_error("PCSX2 GS: cannot preserve floating environment");
            if (std::fesetenv(FE_DFL_ENV)!=0)
                throw std::runtime_error("PCSX2 GS: cannot select isolated floating environment");
            _mm_setcsr(0x1f80);
        }
        ~HostScope()
        { (void)std::fesetenv(&floating); _mm_setcsr(mxcsr); errno=error; SetLastError(lastError); }
    };
    void require(bool value,const char* message)
    { if (!value) throw std::runtime_error(message); }
    std::filesystem::path setting(const char* key,bool directory)
    {
        const char* text=std::getenv(key);
        require(text && *text,"PCSX2 GS: required absolute path setting is missing");
        const auto path=std::filesystem::u8path(text);
        require(path.is_absolute(),"PCSX2 GS: relative host path rejected");
        require(directory?std::filesystem::is_directory(path):std::filesystem::is_regular_file(path),"PCSX2 GS: configured input path does not exist");
        return path;
    }
    std::string utf8(const std::filesystem::path& path)
    { const auto s=path.u8string(); return {reinterpret_cast<const char*>(s.data()),s.size()}; }
    uint32_t transferBits(uint32_t psm)
    {
        switch (psm)
        {
        case 0: case 48: return 32;
        case 1: case 49: return 24;
        case 2: case 10: case 50: case 58: return 16;
        case 19: case 27: return 8;
        case 20: case 36: case 44: return 4;
        default: throw std::runtime_error("PCSX2 GS: unsupported transfer PSM");
        }
    }

    class GSPcsx2Backend final : public GSRasterBackend,public GSPrivilegedSnapshotSink
    {
        struct Api
        {
            HMODULE library=nullptr;
#define GS_ENTRY(name) decltype(&name) name=nullptr
            GS_ENTRY(ae3_gs_error); GS_ENTRY(ae3_gs_create); GS_ENTRY(ae3_gs_close);
            GS_ENTRY(ae3_gs_reset); GS_ENTRY(ae3_gs_seed); GS_ENTRY(ae3_gs_gif);
            GS_ENTRY(ae3_gs_image); GS_ENTRY(ae3_gs_flush); GS_ENTRY(ae3_gs_finish);
            GS_ENTRY(ae3_gs_snapshot); GS_ENTRY(ae3_gs_fifo); GS_ENTRY(ae3_gs_write_pixel);
            GS_ENTRY(ae3_gs_read_pixel); GS_ENTRY(ae3_gs_privileged); GS_ENTRY(ae3_gs_frame);
            GS_ENTRY(ae3_gs_crt_hint); GS_ENTRY(ae3_gs_presentation); GS_ENTRY(ae3_gs_device_info);
#undef GS_ENTRY
            template<class T> void load(T& target,const char* name)
            {
                target=reinterpret_cast<T>(GetProcAddress(library,name));
                if (!target) throw std::runtime_error(std::string("PCSX2 GS: missing module entry ")+name);
            }
        } m_api;
        std::shared_ptr<GSCrtHintBinding> m_crtBinding;
        bool m_created=false;
        uint8_t* m_external=nullptr;
        GSTransferCommand m_transfer{};
        GSTransferSnapshot m_state{};
        uint64_t m_uploaded=0;
        std::vector<uint8_t> m_fifo;
        size_t m_fifoPosition=0;
        std::optional<GSPrivilegedSnapshot> m_privileged;

        void check(int success) const
        {
            if (success!=1)
                throw std::runtime_error(std::string("PCSX2 GS: ")+(m_api.ae3_gs_error?m_api.ae3_gs_error():"module error unavailable"));
        }
        void ready() const { require(m_created,"PCSX2 GS: device is not initialized"); }
        void send(const ae3_gif_bridge::Packet& packet,bool clut=false)
        { check(m_api.ae3_gs_gif(packet.bytes.data(),static_cast<uint32_t>(packet.bytes.size()),clut?1u:0u)); }
        void clearTransfer()
        {
            m_transfer={}; m_transfer.direction=3;
            m_state={}; m_state.direction=3;
            m_uploaded=0; m_fifo.clear(); m_fifoPosition=0; m_privileged.reset();
        }
        uint32_t m_blankDiagnostics=0;
        void frameDiagnostic(const char* result,const GSPrivilegedSnapshot& snapshot,const GSPresentationRequest& request) const
        {
            const auto& v=snapshot.values;
            std::fprintf(stderr,"[PCSX2 GS] pcrtc_%s tick=%llu PMODE=%016llx SMODE1=%016llx SMODE2=%016llx SYNCV=%016llx CSR=%016llx DISPFB1=%016llx DISPLAY1=%016llx DISPFB2=%016llx DISPLAY2=%016llx EXTBUF=%016llx EXTDATA=%016llx EXTWRITE=%016llx ctx0={fbp:%u,fbw:%u,psm:%u,mask:%08x} ctx1={fbp:%u,fbw:%u,psm:%u,mask:%08x}\n",
                result,static_cast<unsigned long long>(snapshot.vsyncTick),
                static_cast<unsigned long long>(v[0]),static_cast<unsigned long long>(v[1]),static_cast<unsigned long long>(v[2]),
                static_cast<unsigned long long>(v[6]),static_cast<unsigned long long>(v[15]),static_cast<unsigned long long>(v[7]),
                static_cast<unsigned long long>(v[8]),static_cast<unsigned long long>(v[9]),static_cast<unsigned long long>(v[10]),
                static_cast<unsigned long long>(v[11]),static_cast<unsigned long long>(v[12]),static_cast<unsigned long long>(v[13]),
                request.contextFrames[0].fbp,request.contextFrames[0].fbw,request.contextFrames[0].psm,request.contextFrames[0].fbmsk,
                request.contextFrames[1].fbp,request.contextFrames[1].fbw,request.contextFrames[1].psm,request.contextFrames[1].fbmsk);
        }
    public:
        explicit GSPcsx2Backend(const GSRegisters& registers):m_crtBinding(bindGsCrtPresentationHint(registers)) {}
        ~GSPcsx2Backend() override
        {
            const HostScope environment;
            if (m_created)
            {
                try { check(m_api.ae3_gs_close()); }
                catch (...)
                {
                    ps2x::iop::research::deferCurrentFailure();
                    std::fputs("[PCSX2 GS] owning-thread shutdown failed; strict failure deferred\n",stderr);
                }
            }
            if (m_api.library) FreeLibrary(m_api.library);
        }
        bool wantsPrivilegedSnapshots() const noexcept override { return true; }
        void closeOwnedBackend() override
        {
            const HostScope environment;
            if (m_created) { m_created=false; check(m_api.ae3_gs_close()); }
        }
        void preparePrivilegedSnapshot(const GSPrivilegedSnapshot& snapshot) override
        {
            const HostScope environment; ready();
            require(!m_privileged,"PCSX2 GS: unconsumed privileged snapshot");
            m_privileged=snapshot;
        }
        void Initialize(uint8_t* vram,uint32_t size) override
        {
            const HostScope environment;
            require(!m_api.library && vram && size==memoryBytes,"PCSX2 GS: requires one initial exact 4-MiB allocation");
            const auto dll=setting("PS2X_RESEARCH_GS_PCSX2_DLL",false);
            const auto resources=utf8(setting("PS2X_RESEARCH_GS_PCSX2_RESOURCES",true));
            const auto scratch=utf8(setting("PS2X_RESEARCH_GS_PCSX2_SCRATCH",true));
            m_api.library=LoadLibraryExW(dll.c_str(),nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
            require(m_api.library!=nullptr,"PCSX2 GS: cannot load configured GS-only module");
#define LOAD(name) m_api.load(m_api.name,#name)
            LOAD(ae3_gs_error); LOAD(ae3_gs_create); LOAD(ae3_gs_close); LOAD(ae3_gs_reset);
            LOAD(ae3_gs_seed); LOAD(ae3_gs_gif); LOAD(ae3_gs_image); LOAD(ae3_gs_flush);
            LOAD(ae3_gs_finish); LOAD(ae3_gs_snapshot); LOAD(ae3_gs_fifo); LOAD(ae3_gs_write_pixel);
            LOAD(ae3_gs_read_pixel); LOAD(ae3_gs_privileged); LOAD(ae3_gs_frame);
            LOAD(ae3_gs_crt_hint); LOAD(ae3_gs_presentation); LOAD(ae3_gs_device_info);
#undef LOAD
            // Set before create so partial device/core initialization is also
            // closed by the owning worker's destruction path after a failure.
            m_created=true;
            check(m_api.ae3_gs_create(resources.c_str(),scratch.c_str()));
            m_external=vram;
            const std::array<uint8_t,1024> clut{}; const std::array<uint8_t,8> cbp{};
            check(m_api.ae3_gs_seed(vram,size,clut.data(),static_cast<uint32_t>(clut.size()),cbp.data(),static_cast<uint32_t>(cbp.size())));
            clearTransfer();
            uint32_t vendor=0,device=0,software=1; std::array<char,512> name{};
            check(m_api.ae3_gs_device_info(&vendor,&device,&software,name.data(),static_cast<uint32_t>(name.size())));
            require(!software,"PCSX2 GS: software device rejected");
            std::fprintf(stderr,"[PCSX2 GS] hardware D3D11 vendor=%04x device=%04x name=%s; GS-only worker\n",vendor,device,name.data());
        }
        void Reset() override
        { const HostScope environment; ready(); check(m_api.ae3_gs_reset()); clearTransfer(); }
        void Submit(const GSPrimitiveBatch& batch) override
        { const HostScope environment; ready(); if (batch.vertexCount) send(ae3_gif_bridge::draw(batch)); }
        void LoadClut(const GSTex0Reg& tex0,const GSTexClutReg& clut) override
        { const HostScope environment; ready(); send(ae3_gif_bridge::clut(tex0,clut),true); }
        void BeginTransfer(const GSTransferCommand& command) override
        {
            const HostScope environment; ready();
            const auto total=uint64_t(command.trxreg.rrw)*command.trxreg.rrh;
            const auto bits=command.direction==0?transferBits(command.bitbltbuf.dpsm):
                command.direction==1?transferBits(command.bitbltbuf.spsm):0;
            if (command.direction==2)
            { (void)transferBits(command.bitbltbuf.spsm); (void)transferBits(command.bitbltbuf.dpsm); }
            const auto bytes=(total*bits+7)/8;
            require(bytes<=memoryBytes,"PCSX2 GS: transfer exceeds the explicitly admitted 4-MiB core buffer");
            send(ae3_gif_bridge::transfer(command));
            m_transfer=command; m_uploaded=0;
            m_state={}; m_state.x=command.trxpos.dsax; m_state.y=command.trxpos.dsay;
            m_state.totalPixels=static_cast<uint32_t>(total); m_state.direction=command.direction;
            if (command.direction==2) { m_state.copiedPixels=static_cast<uint32_t>(total); m_state.direction=3; }
            if (command.direction==1)
            {
                // The real core synchronizes and downloads the targeted GPU
                // source at InitReadFIFO. Own bytes before accepting another
                // transfer; arbitrary guest consume sizes retain exact order.
                m_fifo.assign(static_cast<size_t>((bytes+15)&~uint64_t{15}),0);
                m_fifoPosition=0;
                if (!m_fifo.empty()) check(m_api.ae3_gs_fifo(m_fifo.data(),static_cast<uint32_t>(m_fifo.size())));
                m_fifo.resize(static_cast<size_t>(bytes));
                m_state.copiedPixels=static_cast<uint32_t>(total);
            }
        }
        void UploadImage(const uint8_t* data,uint32_t count) override
        {
            const HostScope environment; ready();
            if (!count) return;
            require(data && count<=memoryBytes,"PCSX2 GS: invalid bounded image span");
            if (m_state.direction!=0 || !m_state.totalPixels) return;
            check(m_api.ae3_gs_image(data,count));
            const uint32_t bits=transferBits(m_transfer.bitbltbuf.dpsm);
            m_uploaded+=count;
            m_state.copiedPixels=static_cast<uint32_t>(std::min<uint64_t>(m_state.totalPixels,m_uploaded*8/bits));
            if (m_state.copiedPixels>=m_state.totalPixels) { m_state.direction=3; m_state.totalPixels=0; }
            else
            {
                m_state.x=m_transfer.trxpos.dsax+m_state.copiedPixels%m_transfer.trxreg.rrw;
                m_state.y=m_transfer.trxpos.dsay+m_state.copiedPixels/m_transfer.trxreg.rrw;
            }
        }
        void Flush() override { const HostScope environment; ready(); check(m_api.ae3_gs_flush()); }
        void TextureFlush() override
        {
            const HostScope environment; ready();
            ae3_gif_bridge::Packet packet; packet.ad(GS_REG_TEXFLUSH,0); packet.finish(); send(packet);
        }
        void Sync(GSSyncReason) override
        { const HostScope environment; ready(); check(m_api.ae3_gs_finish()); }
        PresentationFrame Present(const GSPresentationRequest& request) override
        {
            const HostScope environment; ready();
            require(m_privileged && m_privileged->vsyncTick==request.vsyncTick,"PCSX2 GS: missing exact EE-prepared presentation snapshot");
            const auto snapshot=*m_privileged; m_privileged.reset();
            const auto& v=snapshot.values;
            require(v[0]==request.pmode && v[2]==request.smode2 && v[7]==request.dispfb1 && v[8]==request.display1 &&
                v[9]==request.dispfb2 && v[10]==request.display2 && v[14]==request.bgcolor,"PCSX2 GS: presentation scalar copy mismatch");
            check(m_api.ae3_gs_crt_hint(snapshot.crt.known?1u:0u,snapshot.crt.videoMode,snapshot.crt.interlaced,snapshot.crt.frameMode));
            check(m_api.ae3_gs_privileged(v.data(),static_cast<uint32_t>(v.size())));
            const int frameStatus=m_api.ae3_gs_frame(static_cast<uint32_t>((v[15]>>13)&1));
            if (frameStatus==AE3_GS_FRAME_BLANK)
            {
                if (m_blankDiagnostics++<4u) frameDiagnostic("blank",snapshot,request);
                return {};
            }
            if (frameStatus!=1) frameDiagnostic("frame_error",snapshot,request);
            check(frameStatus);
            PresentationFrame frame;
            const int queryStatus=m_api.ae3_gs_presentation(nullptr,0,&frame.width,&frame.height);
            if (queryStatus!=1) frameDiagnostic("surface_error",snapshot,request);
            check(queryStatus);
            frame.pixels.resize(size_t(frame.width)*frame.height*4);
            check(m_api.ae3_gs_presentation(frame.pixels.data(),static_cast<uint32_t>(frame.pixels.size()),&frame.width,&frame.height));
            frame.pixels.resize(size_t(frame.width)*frame.height*4);
            // The monitor/TV output is opaque. Internal GS texture/VRAM alpha
            // and all FIFO/readback APIs retain their original values.
            for (size_t i=3;i<frame.pixels.size();i+=4) frame.pixels[i]=255;
            frame.displayFbp=static_cast<uint32_t>(((v[0]&1)?v[7]:v[9])&0x1ff);
            frame.sourceFbp=frame.displayFbp;
            return frame;
        }
        bool ClearFramebuffer(const GSContext& context,uint32_t rgba) override
        {
            const HostScope environment; ready();
            require(context.frame.fbw!=0,"PCSX2 GS: clear with zero framebuffer width");
            require(context.frame.psm==0 || context.frame.psm==1 || context.frame.psm==2 || context.frame.psm==10,"PCSX2 GS: unsupported framebuffer clear PSM");
            GSPrimitiveBatch batch{}; batch.state.context=context;
            batch.state.prim.type=GS_PRIM_SPRITE; batch.state.colclamp=1;
            batch.state.context.xyoffset={}; batch.state.context.test=0; batch.state.context.zbuf.zmask=true;
            batch.vertexCount=2;
            batch.vertices[0].x=static_cast<float>(context.scissor.x0);
            batch.vertices[0].y=static_cast<float>(context.scissor.y0);
            batch.vertices[1].x=static_cast<float>(std::max(context.scissor.x0,context.scissor.x1)+1u);
            batch.vertices[1].y=static_cast<float>(std::max(context.scissor.y0,context.scissor.y1)+1u);
            for (auto& vertex:batch.vertices)
            { vertex.r=uint8_t(rgba); vertex.g=uint8_t(rgba>>8); vertex.b=uint8_t(rgba>>16); vertex.a=uint8_t(rgba>>24); }
            send(ae3_gif_bridge::draw(batch)); return true;
        }
        uint32_t ConsumeLocalToHostBytes(uint8_t* destination,uint32_t maximum) override
        {
            const HostScope environment; ready();
            if (!destination || !maximum) return 0;
            const size_t count=std::min<size_t>(maximum,m_fifo.size()-m_fifoPosition);
            if (count) std::memcpy(destination,m_fifo.data()+m_fifoPosition,count);
            m_fifoPosition+=count; return static_cast<uint32_t>(count);
        }
        uint32_t ReadVram(uint32_t psm,uint32_t base,uint32_t bw,uint32_t x,uint32_t y) const override
        {
            const HostScope environment; ready(); uint32_t value=0;
            check(m_api.ae3_gs_read_pixel(psm,base,bw,x,y,&value)); return value;
        }
        void WriteVram(uint32_t psm,uint32_t base,uint32_t bw,uint32_t x,uint32_t y,uint32_t value) override
        { const HostScope environment; ready(); check(m_api.ae3_gs_write_pixel(psm,base,bw,x,y,value)); }
        void SnapshotVram(std::vector<uint8_t>& out) const override
        {
            const HostScope environment; ready(); out.resize(memoryBytes);
            check(m_api.ae3_gs_snapshot(out.data(),memoryBytes));
            std::memcpy(m_external,out.data(),memoryBytes);
        }
        GSTransferSnapshot GetTransferSnapshot() const override
        {
            const HostScope environment; ready(); auto state=m_state;
            state.localToHostPendingBytes=m_fifo.size()-m_fifoPosition; return state;
        }
    };
}

std::unique_ptr<GSRasterBackend> maybeUsePcsx2GsBackend(std::unique_ptr<GSRasterBackend> backend,const GSRegisters* registers)
{
    const HostScope environment;
#if defined(PS2X_RESEARCH_PRIVATE_IO) && PS2X_RESEARCH_PRIVATE_IO
    const char* flag=std::getenv("PS2X_RESEARCH_GS_PCSX2");
    if (flag && std::strcmp(flag,"0")!=0)
    {
        require(std::strcmp(flag,"1")==0,"PCSX2 GS: opt-in flag must be 0 or 1");
        require(registers!=nullptr,"PCSX2 GS: CRT registration requires owning GS register storage");
        return makeGsWorkerBackend(std::make_unique<GSPcsx2Backend>(*registers));
    }
#endif
    return backend;
}
