#pragma once
#include <cstdint>
#include <cstdio>
#include <sstream>
#include "ps2x/iop/research_failure.h"

namespace research_vif1_suspend
{
    struct Head
    {
        uint32_t word=0u, bytes=0u, stat=0u;
        bool vuBusy=false, path1=false, path2=false, path3=false;
    };
    struct Exposure
    {
        uint64_t sets=0u, resumes=0u, blocked=0u, possibleProgress=0u;
        Head firstSet{},lastSet{},firstResume{},lastResume{};
        static void print(const char *name,const Head &head)
        {
            std::fprintf(stderr,"\"%s\":{\"head\":%u,\"bytes\":%u,\"VEW\":%u,\"VGW\":%u,\"vuBusy\":%u,\"path1\":%u,\"path2\":%u,\"path3\":%u}",
                name,head.word,head.bytes,(head.stat>>2u)&1u,(head.stat>>3u)&1u,
                head.vuBusy,head.path1,head.path2,head.path3);
        }
        ~Exposure()
        {
            std::fprintf(stderr,"[vif1-dma-hold] {\"schema\":1,\"sets\":%llu,\"resumes\":%llu,\"blocked\":%llu,\"possible_progress\":%llu,",
                static_cast<unsigned long long>(sets),static_cast<unsigned long long>(resumes),
                static_cast<unsigned long long>(blocked),static_cast<unsigned long long>(possibleProgress));
            print("first_set",firstSet);std::fputc(',',stderr);print("last_set",lastSet);std::fputc(',',stderr);
            print("first_resume",firstResume);std::fputc(',',stderr);print("last_resume",lastResume);
            std::fputs(",\"hardware_fifo_identity_proven\":false}\n",stderr);
        }
    };
    inline Exposure exposure;

    inline void observe(bool setting,const Head &head)
    {
        // These are precisely the existing consumeVif1Data wait predicates.
        // STAT/Waiting are recorded, never substituted for a fresh busy query.
        const uint8_t opcode=static_cast<uint8_t>((head.word>>24u)&0x7fu);
        const bool waitsForVu=opcode==0x10u || opcode==0x11u || opcode==0x13u ||
            opcode==0x14u || opcode==0x15u || opcode==0x17u || opcode==0x4au;
        const bool waitsForGif12=opcode==0x11u || opcode==0x13u || opcode==0x15u;
        const bool vuWait=waitsForVu && head.vuBusy;
        const bool gifWait=(waitsForGif12 && (head.path1 || head.path2)) || (opcode==0x13u && head.path3);
        if(setting)
        {
            if(exposure.sets++==0u)exposure.firstSet=head;
            exposure.lastSet=head;
        }
        else
        {
            if(exposure.resumes++==0u)exposure.firstResume=head;
            exposure.lastResume=head;
        }
        if(head.bytes>=4u && (vuWait || gifWait))
        {
            ++exposure.blocked;
            return;
        }
        ++exposure.possibleProgress;
        std::ostringstream message;
        message<<"VIF1 held DMA backlog head may progress; hardware FIFO ownership is unresolved phase="
            <<(setting?"set":"resume")<<" head=0x"<<std::hex<<head.word<<" bytes=0x"<<head.bytes
            <<" stat=0x"<<head.stat<<" vu_busy="<<head.vuBusy<<" path1="<<head.path1
            <<" path2="<<head.path2<<" path3="<<head.path3;
        throw ps2x::iop::research::UnimplementedService(message.str());
    }
}
