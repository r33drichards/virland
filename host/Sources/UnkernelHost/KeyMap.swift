import AppKit
import Foundation

/// Valid XKB v1 US-QWERTY keymap string sent over VGPU_OOB_INLINE_BLOB
/// for wl_keyboard.keymap, plus macOS virtual keyCode -> Linux evdev scancode table.
enum KeyMap {
    static let xkbKeymapData: Data = {
        let keymap = """
        xkb_keymap {
        xkb_keycodes "(unnamed)" {
            minimum = 8;
            maximum = 255;
            <ESC>  = 9;
            <AE01> = 10; <AE02> = 11; <AE03> = 12; <AE04> = 13; <AE05> = 14;
            <AE06> = 15; <AE07> = 16; <AE08> = 17; <AE09> = 18; <AE10> = 19;
            <AE11> = 20; <AE12> = 21; <BKSP> = 22; <TAB>  = 23;
            <AD01> = 24; <AD02> = 25; <AD03> = 26; <AD04> = 27; <AD05> = 28;
            <AD06> = 29; <AD07> = 30; <AD08> = 31; <AD09> = 32; <AD10> = 33;
            <AD11> = 34; <AD12> = 35; <RTRN> = 36; <LCTL> = 37;
            <AC01> = 38; <AC02> = 39; <AC03> = 40; <AC04> = 41; <AC05> = 42;
            <AC06> = 43; <AC07> = 44; <AC08> = 45; <AC09> = 46; <AC10> = 47;
            <AC11> = 48; <TLDE> = 49; <LFSH> = 50; <BKSL> = 51;
            <AB01> = 52; <AB02> = 53; <AB03> = 54; <AB04> = 55; <AB05> = 56;
            <AB06> = 57; <AB07> = 58; <AB08> = 59; <AB09> = 60; <AB10> = 61;
            <RTSH> = 62; <LALT> = 64; <SPCE> = 65; <CAPS> = 66;
            <FK01> = 67; <FK02> = 68; <FK03> = 69; <FK04> = 70;
            <FK05> = 71; <FK06> = 72; <FK07> = 73; <FK08> = 74;
            <FK09> = 75; <FK10> = 76; <FK11> = 95; <FK12> = 96;
            <RCTL> = 105; <RALT> = 108;
            <HOME> = 110; <UP>   = 111; <PGUP> = 112;
            <LEFT> = 113; <RGHT> = 114; <END>  = 115;
            <DOWN> = 116; <PGDN> = 117; <DELE> = 119;
            <LWIN> = 133; <RWIN> = 134;
        };
        xkb_types "(unnamed)" {
            virtual_modifiers NumLock,Alt,LevelThree,LAlt,RAlt,RControl,LControl,ScrollLock,LevelFive,AltGr,Meta,Super,Hyper;
            type "ONE_LEVEL" { modifiers = none; };
            type "ALPHABETIC" {
                modifiers = Shift + Lock;
                map[Shift] = Level2;
                map[Lock] = Level2;
            };
            type "TWO_LEVEL" {
                modifiers = Shift;
                map[Shift] = Level2;
            };
        };
        xkb_compatibility "(unnamed)" {
            interpret Any+AnyOf(all) { action = SetMods(modifiers=modMapMods,clearLocks); };
        };
        xkb_symbols "(unnamed)" {
            key <ESC>  { [ Escape ] };
            key <AE01> { [ 1, exclam ] };
            key <AE02> { [ 2, at ] };
            key <AE03> { [ 3, numbersign ] };
            key <AE04> { [ 4, dollar ] };
            key <AE05> { [ 5, percent ] };
            key <AE06> { [ 6, asciicircum ] };
            key <AE07> { [ 7, ampersand ] };
            key <AE08> { [ 8, asterisk ] };
            key <AE09> { [ 9, parenleft ] };
            key <AE10> { [ 0, parenright ] };
            key <AE11> { [ minus, underscore ] };
            key <AE12> { [ equal, plus ] };
            key <BKSP> { [ BackSpace ] };
            key <TAB>  { [ Tab, ISO_Left_Tab ] };
            key <AD01> { [ q, Q ] }; key <AD02> { [ w, W ] }; key <AD03> { [ e, E ] };
            key <AD04> { [ r, R ] }; key <AD05> { [ t, T ] }; key <AD06> { [ y, Y ] };
            key <AD07> { [ u, U ] }; key <AD08> { [ i, I ] }; key <AD09> { [ o, O ] };
            key <AD10> { [ p, P ] }; key <AD11> { [ bracketleft, braceleft ] };
            key <AD12> { [ bracketright, braceright ] };
            key <RTRN> { [ Return ] };
            key <LCTL> { [ Control_L ] };
            key <RCTL> { [ Control_R ] };
            key <AC01> { [ a, A ] }; key <AC02> { [ s, S ] }; key <AC03> { [ d, D ] };
            key <AC04> { [ f, F ] }; key <AC05> { [ g, G ] }; key <AC06> { [ h, H ] };
            key <AC07> { [ j, J ] }; key <AC08> { [ k, K ] }; key <AC09> { [ l, L ] };
            key <AC10> { [ semicolon, colon ] }; key <AC11> { [ apostrophe, quotedbl ] };
            key <TLDE> { [ grave, asciitilde ] };
            key <LFSH> { [ Shift_L ] };
            key <BKSL> { [ backslash, bar ] };
            key <AB01> { [ z, Z ] }; key <AB02> { [ x, X ] }; key <AB03> { [ c, C ] };
            key <AB04> { [ v, V ] }; key <AB05> { [ b, B ] }; key <AB06> { [ n, N ] };
            key <AB07> { [ m, M ] }; key <AB08> { [ comma, less ] };
            key <AB09> { [ period, greater ] }; key <AB10> { [ slash, question ] };
            key <RTSH> { [ Shift_R ] };
            key <LALT> { [ Alt_L ] };
            key <RALT> { [ Alt_R ] };
            key <SPCE> { [ space ] };
            key <CAPS> { [ Caps_Lock ] };
            key <FK01> { [ F1 ] };  key <FK02> { [ F2 ] };  key <FK03> { [ F3 ] };  key <FK04> { [ F4 ] };
            key <FK05> { [ F5 ] };  key <FK06> { [ F6 ] };  key <FK07> { [ F7 ] };  key <FK08> { [ F8 ] };
            key <FK09> { [ F9 ] };  key <FK10> { [ F10 ] }; key <FK11> { [ F11 ] }; key <FK12> { [ F12 ] };
            key <HOME> { [ Home ] }; key <END>  { [ End ] };
            key <PGUP> { [ Prior ] }; key <PGDN> { [ Next ] };
            key <DELE> { [ Delete ] };
            key <UP>   { [ Up ] }; key <DOWN> { [ Down ] };
            key <LEFT> { [ Left ] }; key <RGHT> { [ Right ] };
            key <LWIN> { [ Super_L ] }; key <RWIN> { [ Super_R ] };
            modifier_map Shift   { <LFSH>, <RTSH> };
            modifier_map Lock    { <CAPS> };
            modifier_map Control { <LCTL>, <RCTL> };
            modifier_map Mod1    { <LALT>, <RALT> };
            modifier_map Mod4    { <LWIN>, <RWIN> };
        };
        };
        \0
        """
        return Data(keymap.utf8)
    }()

    /// Maps macOS virtual keyCode (Carbon HIToolbox) to Linux input-event-codes.h keycode.
    static func linuxKeyCode(fromMacKeyCode code: UInt16) -> UInt32? {
        switch code {
        case 0x00: return 30  // A
        case 0x01: return 31  // S
        case 0x02: return 32  // D
        case 0x03: return 33  // F
        case 0x04: return 35  // H
        case 0x05: return 34  // G
        case 0x06: return 44  // Z
        case 0x07: return 45  // X
        case 0x08: return 46  // C
        case 0x09: return 47  // V
        case 0x0B: return 48  // B
        case 0x0C: return 16  // Q
        case 0x0D: return 17  // W
        case 0x0E: return 18  // E
        case 0x0F: return 19  // R
        case 0x10: return 21  // Y
        case 0x11: return 20  // T
        case 0x12: return 2   // 1
        case 0x13: return 3   // 2
        case 0x14: return 4   // 3
        case 0x15: return 5   // 4
        case 0x16: return 7   // 6
        case 0x17: return 6   // 5
        case 0x18: return 13  // =
        case 0x19: return 10  // 9
        case 0x1A: return 8   // 7
        case 0x1B: return 12  // -
        case 0x1C: return 9   // 8
        case 0x1D: return 11  // 0
        case 0x1E: return 27  // ]
        case 0x1F: return 24  // O
        case 0x20: return 22  // U
        case 0x21: return 26  // [
        case 0x22: return 23  // I
        case 0x23: return 25  // P
        case 0x24: return 28  // Return
        case 0x25: return 38  // L
        case 0x26: return 36  // J
        case 0x27: return 40  // '
        case 0x28: return 37  // K
        case 0x29: return 39  // ;
        case 0x2A: return 43  // backslash
        case 0x2B: return 51  // ,
        case 0x2C: return 53  // /
        case 0x2D: return 49  // N
        case 0x2E: return 50  // M
        case 0x2F: return 52  // .
        case 0x30: return 15  // Tab
        case 0x31: return 57  // Space
        case 0x32: return 41  // `
        case 0x33: return 14  // BackSpace
        case 0x35: return 1   // Escape
        case 0x36: return 126 // Right Command -> KEY_RIGHTMETA
        case 0x37: return 125 // Left Command  -> KEY_LEFTMETA
        case 0x38: return 42  // Left Shift
        case 0x39: return 58  // Caps Lock
        case 0x3A: return 56  // Left Alt
        case 0x3B: return 29  // Left Ctrl
        case 0x3C: return 54  // Right Shift
        case 0x3D: return 100 // Right Alt
        case 0x3E: return 97  // Right Ctrl
        case 0x60: return 63  // F5
        case 0x61: return 64  // F6
        case 0x62: return 65  // F7
        case 0x63: return 61  // F3
        case 0x64: return 66  // F8
        case 0x65: return 67  // F9
        case 0x67: return 87  // F11
        case 0x6D: return 68  // F10
        case 0x6F: return 88  // F12
        case 0x72: return 110 // Help/Insert
        case 0x73: return 102 // Home
        case 0x74: return 104 // PageUp
        case 0x75: return 111 // Forward Delete
        case 0x76: return 62  // F4
        case 0x77: return 107 // End
        case 0x78: return 60  // F2
        case 0x79: return 109 // PageDown
        case 0x7A: return 59  // F1
        case 0x7B: return 105 // Left
        case 0x7C: return 106 // Right
        case 0x7D: return 108 // Down
        case 0x7E: return 103 // Up
        default:   return nil
        }
    }

    static func xkbModifiers(from flags: NSEvent.ModifierFlags) -> (depressed: UInt32, locked: UInt32) {
        var depressed: UInt32 = 0
        if flags.contains(.shift)   { depressed |= (1 << 0) }
        if flags.contains(.control) { depressed |= (1 << 2) }
        if flags.contains(.option)  { depressed |= (1 << 3) }
        if flags.contains(.command) { depressed |= (1 << 6) }
        let locked: UInt32 = flags.contains(.capsLock) ? (1 << 1) : 0
        return (depressed, locked)
    }

    /// Maps wp_cursor_shape_v1 shape enum values to native macOS NSCursor.
    static func nsCursor(forWaylandShape shape: UInt32) -> NSCursor {
        switch shape {
        case 1: return .arrow              // default
        case 9: return .iBeam              // text
        case 11: return .pointingHand      // pointer
        case 15: return .openHand          // grab
        case 16: return .closedHand        // grabbing
        case 18, 22, 23: return .resizeLeftRight // e/w/ew-resize
        case 20, 24, 25: return .resizeUpDown    // n/s/ns-resize
        case 29: return .crosshair         // crosshair
        default: return .arrow
        }
    }
}
