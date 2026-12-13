// Storage for PCSX2's global configuration without its constructors: this TU
// deliberately does not include Config.h. Zero means every option off; the
// harness sets the few VU1 options it needs through the real type.
struct Pcsx2Config { alignas(64) unsigned char raw[1 << 18]; };
Pcsx2Config EmuConfig;

// Same idea for the MTVU thread object: THREAD_VU1 is off, so only its
// address and the three no-op members in stubs.cpp are ever used.
class VU_Thread { public: alignas(64) unsigned char raw[(17u << 20)]; };
VU_Thread vu1Thread;
