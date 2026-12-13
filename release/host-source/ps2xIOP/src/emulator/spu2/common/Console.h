#pragma once
#include <cstdio>
struct ComponentConsole {
    template<class... A> void WriteLn(const char* fmt, A... args) const { std::fprintf(stderr, fmt, args...); std::fputc('\n', stderr); }
    template<class... A> void Error(const char* fmt, A... args) const { WriteLn(fmt, args...); }
    template<class... A> void Warning(const char* fmt, A... args) const { WriteLn(fmt, args...); }
};
inline ComponentConsole Console;
inline ComponentConsole DevCon;
