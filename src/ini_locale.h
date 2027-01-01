#pragma once

#include <locale.h>
#include <string.h>

// The system UCRT can share a locale with the game. INI files always use ASCII keys and decimal
// points. Never call setlocale on a game thread. Construct on first use, outside DLL startup.
inline _locale_t IniLocale()
{
    struct Locale
    {
        _locale_t value = _create_locale(LC_ALL, "C");
        ~Locale() { if (value) _free_locale(value); }
    };
    static const Locale locale;
    return locale.value;
}

inline bool IniEqual(const char* a, const char* b)
{
    return _stricmp_l(a, b, IniLocale()) == 0;
}

inline bool IniEqual(const char* a, const char* b, size_t length)
{
    return _strnicmp_l(a, b, length, IniLocale()) == 0;
}
