// Link-time replacement for the shared COMDAT copies of ps2_log::log_entry and
// ps2_log::log_exit that every generated EE object calls (AGRESSIVE_LOGS=1).
// Same observable behaviour: when the owned trace stream is not good() - the
// state PS2X_RESEARCH_FUNCTION_TRACE=0 sets - every operator<< and flush() of
// the original is a no-op, so only the depth bookkeeping remains.
// Must be listed BEFORE the EE objects so the linker keeps this definition.
#include <ostream>

namespace ps2_log
{
std::ostream &log_stream(); // shared inline definitions stay in the EE objects
int &depth();

inline void log_entry(const char *name)
{
    std::ostream &out = log_stream();
    if (!out.good())
    {
        depth()++;
        return;
    }
    for (int i = 0; i < depth(); ++i)
        out << '\t';
    out << ">> " << name << " enter\n";
    out.flush();
    depth()++;
}

inline void log_exit(const char *name)
{
    depth()--;
    std::ostream &out = log_stream();
    if (!out.good())
        return;
    for (int i = 0; i < depth(); ++i)
        out << '\t';
    out << "<< " << name << " exit\n";
    out.flush();
}
}

// Keeps both inline functions emitted in this object.
extern "C" void (*const ae3_fast_log_anchor[])(const char *) = {&ps2_log::log_entry, &ps2_log::log_exit};
