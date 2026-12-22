// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <keymap.h>

#include <string.h>

/*
 * MUPIX Userspace Multi-Layout Keymap Engine (0.7-G).
 *
 * Pure freestanding C11 (zero dynamic allocation, zero kernel dependency) so
 * the exact same translator runs in user/consrv, future dispsrv/inputsrv, and
 * host tests (tests/test_input_unified.c).
 */

typedef struct key_sym
{
    uint32_t normal;  /* Unicode codepoint (0 = none) */
    uint32_t shifted; /* Shift layer */
    uint32_t altgr;   /* Right-Alt (AltGr) layer */
    uint8_t  is_alpha; /* 1 = affected by CapsLock XOR Shift */
} key_sym_t;

static int encode_utf8(uint32_t cp, uint8_t out[MUPIX_KEYMAP_OUT_MAX])
{
    if (cp == 0)
        return 0;
    if (cp < 0x80u)
    {
        out[0] = (uint8_t)cp;
        return 1;
    }
    if (cp < 0x800u)
    {
        out[0] = (uint8_t)(0xC0u | (cp >> 6));
        out[1] = (uint8_t)(0x80u | (cp & 0x3Fu));
        return 2;
    }
    if (cp < 0x10000u)
    {
        out[0] = (uint8_t)(0xE0u | (cp >> 12));
        out[1] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
        out[2] = (uint8_t)(0x80u | (cp & 0x3Fu));
        return 3;
    }
    return 0;
}

static int lookup_us(uint16_t code, key_sym_t *s)
{
    memset(s, 0, sizeof(*s));
    switch (code)
    {
    case MUPIX_KEY_ESC:        s->normal = 0x1Bu; s->shifted = 0x1Bu; return 1;
    case MUPIX_KEY_1:          s->normal = '1'; s->shifted = '!'; return 1;
    case MUPIX_KEY_2:          s->normal = '2'; s->shifted = '@'; return 1;
    case MUPIX_KEY_3:          s->normal = '3'; s->shifted = '#'; return 1;
    case MUPIX_KEY_4:          s->normal = '4'; s->shifted = '$'; return 1;
    case MUPIX_KEY_5:          s->normal = '5'; s->shifted = '%'; return 1;
    case MUPIX_KEY_6:          s->normal = '6'; s->shifted = '^'; return 1;
    case MUPIX_KEY_7:          s->normal = '7'; s->shifted = '&'; return 1;
    case MUPIX_KEY_8:          s->normal = '8'; s->shifted = '*'; return 1;
    case MUPIX_KEY_9:          s->normal = '9'; s->shifted = '('; return 1;
    case MUPIX_KEY_0:          s->normal = '0'; s->shifted = ')'; return 1;
    case MUPIX_KEY_MINUS:      s->normal = '-'; s->shifted = '_'; return 1;
    case MUPIX_KEY_EQUAL:      s->normal = '='; s->shifted = '+'; return 1;
    case MUPIX_KEY_BACKSPACE:  s->normal = 0x7Fu; s->shifted = 0x7Fu; return 1;
    case MUPIX_KEY_TAB:        s->normal = '\t'; s->shifted = '\t'; return 1;
    case MUPIX_KEY_Q:          s->normal = 'q'; s->shifted = 'Q'; s->is_alpha = 1; return 1;
    case MUPIX_KEY_W:          s->normal = 'w'; s->shifted = 'W'; s->is_alpha = 1; return 1;
    case MUPIX_KEY_E:          s->normal = 'e'; s->shifted = 'E'; s->is_alpha = 1; return 1;
    case MUPIX_KEY_R:          s->normal = 'r'; s->shifted = 'R'; s->is_alpha = 1; return 1;
    case MUPIX_KEY_T:          s->normal = 't'; s->shifted = 'T'; s->is_alpha = 1; return 1;
    case MUPIX_KEY_Y:          s->normal = 'y'; s->shifted = 'Y'; s->is_alpha = 1; return 1;
    case MUPIX_KEY_U:          s->normal = 'u'; s->shifted = 'U'; s->is_alpha = 1; return 1;
    case MUPIX_KEY_I:          s->normal = 'i'; s->shifted = 'I'; s->is_alpha = 1; return 1;
    case MUPIX_KEY_O:          s->normal = 'o'; s->shifted = 'O'; s->is_alpha = 1; return 1;
    case MUPIX_KEY_P:          s->normal = 'p'; s->shifted = 'P'; s->is_alpha = 1; return 1;
    case MUPIX_KEY_LEFTBRACE:  s->normal = '['; s->shifted = '{'; return 1;
    case MUPIX_KEY_RIGHTBRACE: s->normal = ']'; s->shifted = '}'; return 1;
    case MUPIX_KEY_ENTER:
    case MUPIX_KEY_KPENTER:    s->normal = '\n'; s->shifted = '\n'; return 1;
    case MUPIX_KEY_A:          s->normal = 'a'; s->shifted = 'A'; s->is_alpha = 1; return 1;
    case MUPIX_KEY_S:          s->normal = 's'; s->shifted = 'S'; s->is_alpha = 1; return 1;
    case MUPIX_KEY_D:          s->normal = 'd'; s->shifted = 'D'; s->is_alpha = 1; return 1;
    case MUPIX_KEY_F:          s->normal = 'f'; s->shifted = 'F'; s->is_alpha = 1; return 1;
    case MUPIX_KEY_G:          s->normal = 'g'; s->shifted = 'G'; s->is_alpha = 1; return 1;
    case MUPIX_KEY_H:          s->normal = 'h'; s->shifted = 'H'; s->is_alpha = 1; return 1;
    case MUPIX_KEY_J:          s->normal = 'j'; s->shifted = 'J'; s->is_alpha = 1; return 1;
    case MUPIX_KEY_K:          s->normal = 'k'; s->shifted = 'K'; s->is_alpha = 1; return 1;
    case MUPIX_KEY_L:          s->normal = 'l'; s->shifted = 'L'; s->is_alpha = 1; return 1;
    case MUPIX_KEY_SEMICOLON:  s->normal = ';'; s->shifted = ':'; return 1;
    case MUPIX_KEY_APOSTROPHE: s->normal = '\''; s->shifted = '"'; return 1;
    case MUPIX_KEY_GRAVE:      s->normal = '`'; s->shifted = '~'; return 1;
    case MUPIX_KEY_BACKSLASH:  s->normal = '\\'; s->shifted = '|'; return 1;
    case MUPIX_KEY_Z:          s->normal = 'z'; s->shifted = 'Z'; s->is_alpha = 1; return 1;
    case MUPIX_KEY_X:          s->normal = 'x'; s->shifted = 'X'; s->is_alpha = 1; return 1;
    case MUPIX_KEY_C:          s->normal = 'c'; s->shifted = 'C'; s->is_alpha = 1; return 1;
    case MUPIX_KEY_V:          s->normal = 'v'; s->shifted = 'V'; s->is_alpha = 1; return 1;
    case MUPIX_KEY_B:          s->normal = 'b'; s->shifted = 'B'; s->is_alpha = 1; return 1;
    case MUPIX_KEY_N:          s->normal = 'n'; s->shifted = 'N'; s->is_alpha = 1; return 1;
    case MUPIX_KEY_M:          s->normal = 'm'; s->shifted = 'M'; s->is_alpha = 1; return 1;
    case MUPIX_KEY_COMMA:      s->normal = ','; s->shifted = '<'; return 1;
    case MUPIX_KEY_DOT:        s->normal = '.'; s->shifted = '>'; return 1;
    case MUPIX_KEY_SLASH:      s->normal = '/'; s->shifted = '?'; return 1;
    case MUPIX_KEY_KPASTERISK: s->normal = '*'; s->shifted = '*'; return 1;
    case MUPIX_KEY_SPACE:      s->normal = ' '; s->shifted = ' '; return 1;
    case MUPIX_KEY_102ND:      s->normal = '<'; s->shifted = '>'; return 1;
    case MUPIX_KEY_KP7:        s->normal = '7'; s->shifted = '7'; return 1;
    case MUPIX_KEY_KP8:        s->normal = '8'; s->shifted = '8'; return 1;
    case MUPIX_KEY_KP9:        s->normal = '9'; s->shifted = '9'; return 1;
    case MUPIX_KEY_KPMINUS:    s->normal = '-'; s->shifted = '-'; return 1;
    case MUPIX_KEY_KP4:        s->normal = '4'; s->shifted = '4'; return 1;
    case MUPIX_KEY_KP5:        s->normal = '5'; s->shifted = '5'; return 1;
    case MUPIX_KEY_KP6:        s->normal = '6'; s->shifted = '6'; return 1;
    case MUPIX_KEY_KPPLUS:     s->normal = '+'; s->shifted = '+'; return 1;
    case MUPIX_KEY_KP1:        s->normal = '1'; s->shifted = '1'; return 1;
    case MUPIX_KEY_KP2:        s->normal = '2'; s->shifted = '2'; return 1;
    case MUPIX_KEY_KP3:        s->normal = '3'; s->shifted = '3'; return 1;
    case MUPIX_KEY_KP0:        s->normal = '0'; s->shifted = '0'; return 1;
    case MUPIX_KEY_KPDOT:      s->normal = '.'; s->shifted = '.'; return 1;
    case MUPIX_KEY_KPSLASH:    s->normal = '/'; s->shifted = '/'; return 1;
    default:                   return 0;
    }
}

/* Turkish Q layout (ISO/TR-Q with full UTF-8 Turkish letters + AltGr). */
static int lookup_trq(uint16_t code, key_sym_t *s)
{
    if (!lookup_us(code, s))
        return 0;

    switch (code)
    {
    case MUPIX_KEY_GRAVE:      s->normal = '"';    s->shifted = 0x00E9u; s->altgr = '<';    break; /* " / é */
    case MUPIX_KEY_1:          s->normal = '1';    s->shifted = '!';     s->altgr = '>';    break;
    case MUPIX_KEY_2:          s->normal = '2';    s->shifted = '\'';    s->altgr = 0x00A3u; break; /* £ */
    case MUPIX_KEY_3:          s->normal = '3';    s->shifted = '^';     s->altgr = '#';    break;
    case MUPIX_KEY_4:          s->normal = '4';    s->shifted = '+';     s->altgr = '$';    break;
    case MUPIX_KEY_5:          s->normal = '5';    s->shifted = '%';     s->altgr = 0x00BDu; break; /* ½ */
    case MUPIX_KEY_6:          s->normal = '6';    s->shifted = '&';     s->altgr = 0;      break;
    case MUPIX_KEY_7:          s->normal = '7';    s->shifted = '/';     s->altgr = '{';    break;
    case MUPIX_KEY_8:          s->normal = '8';    s->shifted = '(';     s->altgr = '[';    break;
    case MUPIX_KEY_9:          s->normal = '9';    s->shifted = ')';     s->altgr = ']';    break;
    case MUPIX_KEY_0:          s->normal = '0';    s->shifted = '=';     s->altgr = '}';    break;
    case MUPIX_KEY_MINUS:      s->normal = '*';    s->shifted = '?';     s->altgr = '\\';   break;
    case MUPIX_KEY_EQUAL:      s->normal = '-';    s->shifted = '_';     s->altgr = '|';    break;
    case MUPIX_KEY_Q:          s->altgr = '@';                                              break;
    case MUPIX_KEY_E:          s->altgr = 0x20ACu;                                          break; /* € */
    case MUPIX_KEY_I:          s->normal = 0x0131u; s->shifted = 'I';    s->is_alpha = 1;   break; /* ı / I */
    case MUPIX_KEY_LEFTBRACE:  s->normal = 0x011Fu; s->shifted = 0x011Eu; s->is_alpha = 1;  break; /* ğ / Ğ */
    case MUPIX_KEY_RIGHTBRACE: s->normal = 0x00FCu; s->shifted = 0x00DCu; s->altgr = '~'; s->is_alpha = 1; break; /* ü / Ü */
    case MUPIX_KEY_SEMICOLON:  s->normal = 0x015Fu; s->shifted = 0x015Eu; s->is_alpha = 1;  break; /* ş / Ş */
    case MUPIX_KEY_APOSTROPHE: s->normal = 'i';    s->shifted = 0x0130u; s->is_alpha = 1;   break; /* i / İ */
    case MUPIX_KEY_BACKSLASH:  s->normal = ',';    s->shifted = ';';     s->altgr = '`';    break;
    case MUPIX_KEY_COMMA:      s->normal = 0x00F6u; s->shifted = 0x00D6u; s->is_alpha = 1;  break; /* ö / Ö */
    case MUPIX_KEY_DOT:        s->normal = 0x00E7u; s->shifted = 0x00C7u; s->is_alpha = 1;  break; /* ç / Ç */
    case MUPIX_KEY_SLASH:      s->normal = '.';    s->shifted = ':';     s->altgr = 0;      break;
    case MUPIX_KEY_102ND:      s->normal = '<';    s->shifted = '>';     s->altgr = '|';    break;
    default: break;
    }
    return 1;
}

/* German QWERTZ layout (Y/Z swap + umlauts + AltGr). */
static int lookup_de(uint16_t code, key_sym_t *s)
{
    if (!lookup_us(code, s))
        return 0;

    switch (code)
    {
    case MUPIX_KEY_Y:          s->normal = 'z';     s->shifted = 'Z';     s->is_alpha = 1; break;
    case MUPIX_KEY_Z:          s->normal = 'y';     s->shifted = 'Y';     s->is_alpha = 1; break;
    case MUPIX_KEY_MINUS:      s->normal = 0x00DFu; s->shifted = '?';     s->altgr = '\\'; break; /* ß */
    case MUPIX_KEY_LEFTBRACE:  s->normal = 0x00FCu; s->shifted = 0x00DCu; s->is_alpha = 1; break; /* ü / Ü */
    case MUPIX_KEY_RIGHTBRACE: s->normal = '+';     s->shifted = '*';     s->altgr = '~';  break;
    case MUPIX_KEY_SEMICOLON:  s->normal = 0x00F6u; s->shifted = 0x00D6u; s->is_alpha = 1; break; /* ö / Ö */
    case MUPIX_KEY_APOSTROPHE: s->normal = 0x00E4u; s->shifted = 0x00C4u; s->is_alpha = 1; break; /* ä / Ä */
    case MUPIX_KEY_Q:          s->altgr = '@';                                             break;
    case MUPIX_KEY_7:          s->shifted = '/';    s->altgr = '{';                        break;
    case MUPIX_KEY_8:          s->shifted = '(';    s->altgr = '[';                        break;
    case MUPIX_KEY_9:          s->shifted = ')';    s->altgr = ']';                        break;
    case MUPIX_KEY_0:          s->shifted = '=';    s->altgr = '}';                        break;
    case MUPIX_KEY_SLASH:      s->normal = '-';     s->shifted = '_';                      break;
    default: break;
    }
    return 1;
}

static int parse_layout_name(const char *name, uint32_t *out_id)
{
    if (!name || !out_id)
        return -1;
    if (strcmp(name, "us") == 0)
    {
        *out_id = MUPIX_LAYOUT_US;
        return 0;
    }
    if (strcmp(name, "trq") == 0 || strcmp(name, "tr") == 0)
    {
        *out_id = MUPIX_LAYOUT_TRQ;
        return 0;
    }
    if (strcmp(name, "de") == 0)
    {
        *out_id = MUPIX_LAYOUT_DE;
        return 0;
    }
    return -1;
}

int mupix_keymap_init(mupix_keymap_state_t *st, const char *layout_name)
{
    uint32_t id = MUPIX_LAYOUT_US;

    if (!st)
        return -1;
    if (layout_name && parse_layout_name(layout_name, &id) < 0)
        return -1;
    st->layout_id = id;
    st->modifiers = 0;
    return 0;
}

int mupix_keymap_set_layout(mupix_keymap_state_t *st, const char *layout_name)
{
    uint32_t id = MUPIX_LAYOUT_US;

    if (!st || !layout_name)
        return -1;
    if (parse_layout_name(layout_name, &id) < 0)
        return -1;
    st->layout_id = id;
    return 0;
}

const char *mupix_keymap_get_layout(const mupix_keymap_state_t *st)
{
    if (!st)
        return "us";
    switch (st->layout_id)
    {
    case MUPIX_LAYOUT_TRQ: return "trq";
    case MUPIX_LAYOUT_DE:  return "de";
    default:               return "us";
    }
}

const char *mupix_keymap_available_layouts(void)
{
    return "us trq de";
}

static void update_state_modifiers(mupix_keymap_state_t *st, uint16_t code,
                                   int32_t value)
{
    const int down = (value != MUPIX_KEY_RELEASE);
    uint16_t bit = 0;

    switch (code)
    {
    case MUPIX_KEY_LEFTSHIFT:  bit = MUPIX_MOD_LSHIFT; break;
    case MUPIX_KEY_RIGHTSHIFT: bit = MUPIX_MOD_RSHIFT; break;
    case MUPIX_KEY_LEFTCTRL:   bit = MUPIX_MOD_LCTRL;  break;
    case MUPIX_KEY_RIGHTCTRL:  bit = MUPIX_MOD_RCTRL;  break;
    case MUPIX_KEY_LEFTALT:    bit = MUPIX_MOD_LALT;   break;
    case MUPIX_KEY_RIGHTALT:   bit = MUPIX_MOD_RALT;   break;
    case MUPIX_KEY_LEFTMETA:   bit = MUPIX_MOD_LMETA;  break;
    case MUPIX_KEY_RIGHTMETA:  bit = MUPIX_MOD_RMETA;  break;
    case MUPIX_KEY_CAPSLOCK:
        if (value == MUPIX_KEY_PRESS)
            st->modifiers ^= MUPIX_MOD_CAPS;
        return;
    default:
        return;
    }

    if (down)
        st->modifiers |= bit;
    else
        st->modifiers &= (uint16_t)~bit;
}

static int translate_special_seq(uint16_t code,
                                 uint8_t out[MUPIX_KEYMAP_OUT_MAX])
{
    switch (code)
    {
    case MUPIX_KEY_UP:       out[0] = 0x1Bu; out[1] = '['; out[2] = 'A'; return 3;
    case MUPIX_KEY_DOWN:     out[0] = 0x1Bu; out[1] = '['; out[2] = 'B'; return 3;
    case MUPIX_KEY_RIGHT:    out[0] = 0x1Bu; out[1] = '['; out[2] = 'C'; return 3;
    case MUPIX_KEY_LEFT:     out[0] = 0x1Bu; out[1] = '['; out[2] = 'D'; return 3;
    case MUPIX_KEY_HOME:     out[0] = 0x1Bu; out[1] = '['; out[2] = 'H'; return 3;
    case MUPIX_KEY_END:      out[0] = 0x1Bu; out[1] = '['; out[2] = 'F'; return 3;
    case MUPIX_KEY_DELETE:   out[0] = 0x1Bu; out[1] = '['; out[2] = '3'; out[3] = '~'; return 4;
    case MUPIX_KEY_PAGEUP:   out[0] = 0x1Bu; out[1] = '['; out[2] = '5'; out[3] = '~'; return 4;
    case MUPIX_KEY_PAGEDOWN: out[0] = 0x1Bu; out[1] = '['; out[2] = '6'; out[3] = '~'; return 4;
    default:                 return 0;
    }
}

int mupix_keymap_translate(mupix_keymap_state_t *st,
                           const mupix_input_event_t *ev,
                           uint8_t out[MUPIX_KEYMAP_OUT_MAX])
{
    if (!st || !ev || !out)
        return 0;
    if (ev->type != MUPIX_EV_KEY)
        return 0;

    uint16_t mods;
    if (ev->seq != 0)
    {
        /* Kernel-stamped event: keep modifier state synced even across restarts. */
        st->modifiers = ev->modifiers;
        mods = ev->modifiers;
    }
    else
    {
        update_state_modifiers(st, ev->code, ev->value);
        mods = (uint16_t)(st->modifiers | ev->modifiers);
    }

    if (ev->value != MUPIX_KEY_PRESS && ev->value != MUPIX_KEY_REPEAT)
        return 0;

    const int spec = translate_special_seq(ev->code, out);
    if (spec > 0)
        return spec;

    key_sym_t sym;
    int ok = 0;
    switch (st->layout_id)
    {
    case MUPIX_LAYOUT_TRQ: ok = lookup_trq(ev->code, &sym); break;
    case MUPIX_LAYOUT_DE:  ok = lookup_de(ev->code, &sym);  break;
    default:               ok = lookup_us(ev->code, &sym);  break;
    }
    if (!ok)
        return 0;

    const int shift = (mods & MUPIX_MOD_SHIFT) != 0;
    const int caps = (mods & MUPIX_MOD_CAPS) != 0;
    const int ctrl = (mods & MUPIX_MOD_CTRL) != 0;
    const int altgr = (mods & MUPIX_MOD_ALTGR) != 0;

    /* Ctrl + ASCII letter -> control code 0x01..0x1A across all layouts. */
    if (ctrl && !altgr)
    {
        uint32_t base = sym.normal;
        if (base >= 'a' && base <= 'z')
        {
            out[0] = (uint8_t)(base - 'a' + 1);
            return 1;
        }
        if (base >= 'A' && base <= 'Z')
        {
            out[0] = (uint8_t)(base - 'A' + 1);
            return 1;
        }
    }

    uint32_t cp = 0;
    if (altgr && sym.altgr != 0)
    {
        cp = sym.altgr;
    }
    else
    {
        const int use_upper = sym.is_alpha ? (shift ^ caps) : shift;
        cp = use_upper ? (sym.shifted ? sym.shifted : sym.normal) : sym.normal;
    }

    return encode_utf8(cp, out);
}
