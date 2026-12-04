// Keysyms: what a key means, and reading them from a Wayland keymap.
#include "window.h"

struct KeyPair {
    u32 from, to;
};

struct NamedSym {
    const char * name;
    u32          sym;
};

u32
KeysymChar (u32 k)
{
    const KeyPair *      o;
    static const u16     cyrillic[32] = {0x44e, 0x430, 0x431, 0x446, 0x434, 0x435, 0x444, 0x433, 0x445, 0x438, 0x439, 0x43a, 0x43b, 0x43c, 0x43d, 0x43e,
                                         0x43f, 0x44f, 0x440, 0x441, 0x442, 0x443, 0x436, 0x432, 0x44c, 0x44b, 0x437, 0x448, 0x44d, 0x449, 0x447, 0x44a};
    static const KeyPair other[]      = {
        {0x6a3, 0x451},
        {0x6b3, 0x401},
        {0x6a4, 0x454},
        {0x6b4, 0x404},
        {0x6a6, 0x456},
        {0x6b6, 0x406},
        {0x6a7, 0x457},
        {0x6b7, 0x407},
        {0x6ad, 0x491},
        {0x6bd, 0x490},
        {0x1a1, 0x104},
        {0x1b1, 0x105},
        {0x1a3, 0x141},
        {0x1b3, 0x142},
        {0x1a6, 0x15a},
        {0x1b6, 0x15b},
        {0x1a9, 0x160},
        {0x1b9, 0x161},
        {0x1aa, 0x15e},
        {0x1ba, 0x15f},
        {0x1ab, 0x164},
        {0x1bb, 0x165},
        {0x1ac, 0x179},
        {0x1bc, 0x17a},
        {0x1ae, 0x17d},
        {0x1be, 0x17e},
        {0x1af, 0x17b},
        {0x1bf, 0x17c},
        {0x1c6, 0x106},
        {0x1e6, 0x107},
        {0x1c8, 0x10c},
        {0x1e8, 0x10d},
        {0x1ca, 0x118},
        {0x1ea, 0x119},
        {0x1cc, 0x11a},
        {0x1ec, 0x11b},
        {0x1cf, 0x10e},
        {0x1ef, 0x10f},
        {0x1d1, 0x143},
        {0x1f1, 0x144},
        {0x1d2, 0x147},
        {0x1f2, 0x148},
        {0x1d5, 0x150},
        {0x1f5, 0x151},
        {0x1d8, 0x158},
        {0x1f8, 0x159},
        {0x1d9, 0x16e},
        {0x1f9, 0x16f},
        {0x1db, 0x170},
        {0x1fb, 0x171},
        {0x2ab, 0x11e},
        {0x2bb, 0x11f},
        {0x2a9, 0x130},
        {0x2b9, 0x131},
    };

    if ((k >= 0x20 && k < 0x7f) || (k >= 0xa0 && k <= 0xff))
        return k;
    if ((k & 0xff000000) == 0x01000000)
        return k & 0xffffff;
    if (k >= 0xffaa && k <= 0xffb9)
        return k - 0xff80;        // keypad digits and operators
    if (k == 0x20ac)
        return k;
    // Keysyms older than Unicode, for the layouts that still use them.
    if (k >= 0x6c0 && k <= 0x6df)
        return cyrillic[k - 0x6c0];
    if (k >= 0x6e0 && k <= 0x6ff)
        return cyrillic[k - 0x6e0] - 0x20u;
    for (o = other; o < ArrayEnd (other); o++)
        if (o->from == k)
            return o->to;
    return 0;
}

u32
Keypad (u32 sym)
{
    static const KeyPair pad[] = {{0xff95, KEY_HOME}, {0xff96, KEY_LEFT}, {0xff97, KEY_UP}, {0xff98, KEY_RIGHT}, {0xff99, KEY_DOWN}, {0xff9a, KEY_PGUP}, {0xff9b, KEY_PGDN}, {0xff9c, KEY_END}, {0xff9f, KEY_DELETE}, {0xff8d, KEY_ENTER}};
    const KeyPair *      p;

    for (p = pad; p < ArrayEnd (pad); p++)
        if (p->from == sym)
            return p->to;
    return sym;
}

static u32
SymFromName (const char * s, size_t n)
{
    static const NamedSym named[] = {
        {"space", 32},
        {"exclam", 33},
        {"quotedbl", 34},
        {"numbersign", 35},
        {"dollar", 36},
        {"percent", 37},
        {"ampersand", 38},
        {"apostrophe", 39},
        {"parenleft", 40},
        {"parenright", 41},
        {"asterisk", 42},
        {"plus", 43},
        {"comma", 44},
        {"minus", 45},
        {"period", 46},
        {"slash", 47},
        {"colon", 58},
        {"semicolon", 59},
        {"less", 60},
        {"equal", 61},
        {"greater", 62},
        {"question", 63},
        {"at", 64},
        {"bracketleft", 91},
        {"backslash", 92},
        {"bracketright", 93},
        {"asciicircum", 94},
        {"underscore", 95},
        {"grave", 96},
        {"braceleft", 123},
        {"bar", 124},
        {"braceright", 125},
        {"asciitilde", 126},
        {"BackSpace", KEY_BACKSPACE},
        {"Tab", KEY_TAB},
        {"Return", KEY_ENTER},
        {"Escape", KEY_ESC},
        {"Home", KEY_HOME},
        {"Left", KEY_LEFT},
        {"Up", KEY_UP},
        {"Right", KEY_RIGHT},
        {"Down", KEY_DOWN},
        {"Prior", KEY_PGUP},
        {"Page_Up", KEY_PGUP},
        {"Next", KEY_PGDN},
        {"Page_Down", KEY_PGDN},
        {"End", KEY_END},
        {"Menu", KEY_MENU},
        {"F5", KEY_F5},
        {"Delete", KEY_DELETE},
        {"KP_Enter", KEY_ENTER},
        {"KP_Divide", 0xffaf},
        {"KP_Multiply", 0xffaa},
        {"KP_Subtract", 0xffad},
        {"KP_Add", 0xffab},
        {"KP_Decimal", 0xffae},
        {"KP_Home", KEY_HOME},
        {"KP_Left", KEY_LEFT},
        {"KP_Up", KEY_UP},
        {"KP_Right", KEY_RIGHT},
        {"KP_Down", KEY_DOWN},
        {"KP_Prior", KEY_PGUP},
        {"KP_Next", KEY_PGDN},
        {"KP_End", KEY_END},
        {"KP_Delete", KEY_DELETE},
        {"ISO_Left_Tab", KEY_TAB},
    };
    static const char latin1[] =
        "nobreakspace exclamdown cent sterling currency yen brokenbar section diaeresis copyright ordfeminine guillemotleft notsign "
        "hyphen registered macron degree plusminus twosuperior threesuperior acute mu paragraph periodcentered cedilla onesuperior "
        "masculine guillemotright onequarter onehalf threequarters questiondown Agrave Aacute Acircumflex Atilde Adiaeresis Aring AE "
        "Ccedilla Egrave Eacute Ecircumflex Ediaeresis Igrave Iacute Icircumflex Idiaeresis ETH Ntilde Ograve Oacute Ocircumflex "
        "Otilde Odiaeresis multiply Oslash Ugrave Uacute Ucircumflex Udiaeresis Yacute THORN ssharp agrave aacute acircumflex atilde "
        "adiaeresis aring ae ccedilla egrave eacute ecircumflex ediaeresis igrave iacute icircumflex idiaeresis eth ntilde ograve "
        "oacute ocircumflex otilde odiaeresis division oslash ugrave uacute ucircumflex udiaeresis yacute thorn ydiaeresis ";
    size_t           i, m;
    char             c;
    const NamedSym * k;
    const char *     p;
    u32              v    = 0;
    u32              code = 0xa0;

    if (n == 1)
        return (u8) s[0];
    if (n > 2 && s[0] == '0' && s[1] == 'x')
        return (u32) strtoul (s, nullptr, 16);        // libxkbcommon 1.8 and later
    if (n == 4 && !memcmp (s, "KP_", 3) && s[3] >= '0' && s[3] <= '9')
        return 0xffb0 + (u32) (s[3] - '0');
    if (n >= 5 && n <= 7 && s[0] == 'U') {
        for (i = 1; i < n; i++) {
            c = Lower (s[i]);
            if (c >= '0' && c <= '9')
                v = v << 4 | (u32) (c - '0');
            else if (c >= 'a' && c <= 'f')
                v = v << 4 | (u32) (c - 'a' + 10);
            else
                return 0;
        }
        return 0x01000000 | v;
    }
    for (k = named; k < ArrayEnd (named); k++)
        if (strlen (k->name) == n && !memcmp (k->name, s, n))
            return k->sym;
    for (p = latin1; *p; code++) {
        m = strcspn (p, " ");
        if (m == n && !memcmp (p, s, n))
            return code;
        p += m + 1;
    }
    return 0;
}

static bool
IsNameChar (char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

// Reads just enough of the XKB text format: key codes by name, then the symbols
// on each key. end points at the terminating NUL.
void
XkbParse (const char * text, u32 syms[256][4][4])
{
    struct Code {
        char name[8];
        u32  code;
    };
    const char *sym, *p, *stop, *e, *v, *open, *q;
    Code        c;
    size_t      n, i;
    u32         code, group, g, level;
    char        word[16];
    bool        list_is_syms;
    int         depth, braces;
    Vec<Code>   codes = {};

    memset (syms, 0, 256 * sizeof syms[0]);
    sym  = strstr (text, "xkb_symbols");
    p    = strstr (text, "xkb_keycodes");
    stop = strstr (text, "xkb_types");
    if (!sym || !p)
        return;
    if (!stop)
        stop = sym;
    while ((p = strchr (p, '<')) && p < stop) {
        e = strchr (p, '>');
        if (!e)
            break;
        c = {};
        n = (size_t) (e - p - 1);
        v = e + 1;
        while (*v == ' ' || *v == '\t')
            v++;
        if (n < sizeof c.name && *v == '=') {        // "alias <X> = <Y>" has no number and yields 0
            memcpy (c.name, p + 1, n);
            v++;
            while (*v == ' ' || *v == '\t')
                v++;
            c.code = (u32) strtoul (v, nullptr, 10);
            if (c.code && c.code < 256)
                codes.Push (c);
            else if (*v == '<')
                v = strchr (v, '>');
        }
        p = v ? v : e;
    }
    p = sym;
    while ((p = strstr (p, "key <"))) {
        p += 5;
        e    = strchr (p, '>');
        open = e ? strchr (e, '{') : nullptr;
        if (!open)
            break;
        code = 0;
        for (i = 0; i < codes.n; i++)
            if (strlen (codes[i].name) == (size_t) (e - p) && !memcmp (codes[i].name, p, (size_t) (e - p)))
                code = codes[i].code;
        p     = open + 1;
        group = 0;
        memset (word, 0, sizeof word);
        list_is_syms = true;
        for (depth = 1; *p && depth > 0;) {
            if (*p == '"') {        // type names may contain anything
                q = strchr (p + 1, '"');
                if (!q)
                    return codes.Release ();
                p = q + 1;
            } else if (*p == '{')
                depth++, p++;
            else if (*p == '}')
                depth--, p++;
            else if (IsNameChar (*p)) {
                n = 0;
                while (IsNameChar (p[n]))
                    n++;
                memset (word, 0, sizeof word);
                memcpy (word, p, Min (n, sizeof word - 1));
                p += n;
                if (*p == '[') {        // symbols[1]=, type[Group1]=, actions[1]=
                    p++;
                    while (*p && !(*p >= '0' && *p <= '9') && *p != ']')
                        p++;
                    g            = (u32) strtoul (p, nullptr, 10);
                    list_is_syms = !strcmp (word, "symbols");
                    if (list_is_syms && g)
                        group = g - 1;
                    while (*p && *p != ']')
                        p++;
                    if (*p)
                        p++;
                }
            } else if (*p == '[') {
                p++;
                level  = 0;
                braces = 0;
                while (*p && *p != ']') {
                    if (*p == '{')
                        braces++, p++;
                    else if (*p == '}')
                        braces--, p++;
                    else if (*p == ',')
                        level += braces == 0, p++;
                    else if (IsNameChar (*p)) {
                        n = 0;
                        while (IsNameChar (p[n]))
                            n++;
                        if (code && list_is_syms && group < 4 && level < 4 && !syms[code][group][level])
                            syms[code][group][level] = Keypad (SymFromName (p, n));
                        p += n;
                    } else
                        p++;
                }
                if (*p)
                    p++;
                if (list_is_syms)
                    group++;
                list_is_syms = true;
            } else
                p++;
        }
    }
    codes.Release ();
}
