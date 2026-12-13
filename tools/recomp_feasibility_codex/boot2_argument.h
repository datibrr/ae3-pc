// Form des geprüften BOOT2-Arguments (identisch zu boot2.py): cdrom0:\NAME[\NAME...];1
// Komponenten [A-Za-z0-9_.-]{1,32}, nicht "." oder "..", Gesamtlänge <= 64 Zeichen.
// Das Stringbudget 0x100 im Gast-Argblock ist eine begrenzte Hostpolicy, kein belegter Originalkernelvertrag.
#pragma once

#include <string>

namespace ae3::research
{
    inline bool validBoot2Argument(const std::string &value)
    {
        static const std::string prefix = "cdrom0:\\";
        static const std::string suffix = ";1";
        if (value.size() > 64 || value.size() <= prefix.size() + suffix.size() ||
            value.compare(0, prefix.size(), prefix) != 0 ||
            value.compare(value.size() - suffix.size(), suffix.size(), suffix) != 0)
            return false;
        const std::string body = value.substr(prefix.size(), value.size() - prefix.size() - suffix.size());
        size_t begin = 0;
        for (;;)
        {
            const size_t end = body.find('\\', begin);
            const std::string part = body.substr(begin, end == std::string::npos ? std::string::npos : end - begin);
            if (part.empty() || part.size() > 32 || part == "." || part == "..")
                return false;
            for (const char c : part)
            {
                const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' ||
                                c == '.' || c == '-';
                if (!ok)
                    return false;
            }
            if (end == std::string::npos)
                break;
            begin = end + 1;
        }
        return true;
    }
}
