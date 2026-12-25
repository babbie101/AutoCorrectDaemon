#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>

#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cwchar>
#include <deque>
#include <filesystem>
#include <iterator>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "context_scorer.hpp"
#include "symspell.hpp"
#include "user_profile.hpp"
#include "vocab.hpp"

namespace fs = std::filesystem;

namespace {

constexpr UINT WM_TRAYICON = WM_APP + 1;
constexpr UINT TRAY_ICON_ID = 1;
constexpr int HOTKEY_PAUSE_ID = 1;
constexpr UINT_PTR TIMER_SAVE_PROFILE_ID = 1;
constexpr UINT SAVE_INTERVAL_MS = 15000; // Flush dirty profile off hook thread every 15s

constexpr wchar_t MUTEX_NAME[] = L"Local\\AutoCorrectDaemon_SingleInstance_Mutex";
constexpr wchar_t WINDOW_CLASS_NAME[] = L"AutoCorrectDaemonHiddenWindow";

constexpr ULONG_PTR INJECTED_MAGIC = 0xACDC0001u;
constexpr size_t MAX_WORD_LEN = 48;
constexpr size_t MAX_HISTORY = 10;

enum MenuId : UINT {
    IDM_TOGGLE_PAUSE = 1001,
    IDM_STATUS = 1002,
    IDM_OPEN_DATA_DIR = 1003,
    IDM_RELOAD = 1004,
    IDM_EXIT = 1005
};

struct LastCorrection {
    bool active = false;
    std::string raw;
    std::string fixed;
    std::string prev1;
    std::string prev2;
    size_t trailing_apos = 0;
    WORD delim_vk = 0;
    wchar_t delim_char = 0;
    bool end_sentence = false;
};

struct PendingCommit {
    bool active = false;
    std::string prev2;
    std::string prev1;
    std::string word;
};

struct Engine {
    Vocab vocab;
    SymSpell spell;
    UserProfile profile;
    ContextScorer scorer{vocab};
    bool ignore_file_loaded = false;
    bool profile_file_loaded = false;
    long long load_ms = 0;
};

struct AppState {
    std::unique_ptr<Engine> engine;
    fs::path data_dir;
    bool paused = false;
    bool hotkey_registered = false;
    bool tray_added = false;
    bool cleaned_up = false;
    UINT taskbar_created_msg = 0;
    HHOOK keyboard_hook = nullptr;
    HHOOK mouse_hook = nullptr;
    HICON icon_active = nullptr;
    HICON icon_paused = nullptr;
    bool owns_icon_active = false;
    bool owns_icon_paused = false;
    NOTIFYICONDATAW nid{};

    std::string word_buf;
    std::string prev1;
    std::string prev2;
    bool skip_word = false;
    HWND last_fg_hwnd = nullptr;

    LastCorrection last_correction;
    PendingCommit pending_commit;

    uint64_t corrections_count = 0;
    uint64_t undos_count = 0;
    std::deque<std::wstring> recent_history;
};

AppState g_state;

std::wstring ascii_to_wide(const std::string& s) {
    return std::wstring(s.begin(), s.end());
}

void record_history(const std::wstring& entry) {
    g_state.recent_history.push_front(entry);
    while (g_state.recent_history.size() > MAX_HISTORY) {
        g_state.recent_history.pop_back();
    }
}

void flush_pending_commit() {
    if (!g_state.pending_commit.active || !g_state.engine) return;
    const auto& pc = g_state.pending_commit;
    if (!pc.word.empty()) {
        g_state.engine->profile.learn_unigram(pc.word, 1);
        if (!pc.prev1.empty()) {
            uint32_t id1 = g_state.engine->vocab.get_id(ContextScorer::to_lower(pc.prev1));
            uint32_t id2 = g_state.engine->vocab.get_id(ContextScorer::to_lower(pc.word));
            if (id1 != 0 && id2 != 0) {
                g_state.engine->profile.learn_bigram(ContextScorer::pack_bigram(id1, id2), 1);
            }
            if (!pc.prev2.empty()) {
                g_state.engine->profile.learn_trigram(pc.prev2, pc.prev1, pc.word, 1);
            }
        }
    }
    g_state.pending_commit.active = false;
}

void save_profile_if_dirty() {
    if (!g_state.engine || g_state.data_dir.empty()) return;
    if (!g_state.engine->profile.is_dirty()) return;
    g_state.engine->profile.save((g_state.data_dir / "user_profile.bin").string());
}

void reset_word_only() {
    g_state.word_buf.clear();
    g_state.skip_word = false;
}

void reset_all_context() {
    g_state.word_buf.clear();
    g_state.prev1.clear();
    g_state.prev2.clear();
    g_state.skip_word = false;
    g_state.last_correction.active = false;
    g_state.pending_commit.active = false;
}

void advance_context(const std::string& word, bool end_sentence) {
    if (end_sentence) {
        g_state.prev1.clear();
        g_state.prev2.clear();
    } else {
        g_state.prev2 = g_state.prev1;
        g_state.prev1 = word;
    }
}

bool is_pure_modifier(DWORD vk) {
    return vk == VK_SHIFT || vk == VK_LSHIFT || vk == VK_RSHIFT ||
           vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL ||
           vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU ||
           vk == VK_LWIN || vk == VK_RWIN || vk == VK_CAPITAL ||
           vk == VK_NUMLOCK || vk == VK_SCROLL;
}

bool is_navigation_boundary(DWORD vk) {
    return vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN ||
           vk == VK_HOME || vk == VK_END || vk == VK_PRIOR || vk == VK_NEXT ||
           vk == VK_DELETE || vk == VK_ESCAPE || vk == VK_INSERT;
}

bool is_delimiter_char(wchar_t ch) {
    return ch == L' ' || ch == L',' || ch == L'.' || ch == L'!' || ch == L'?' ||
           ch == L';' || ch == L':' || ch == L')' || ch == L']' || ch == L'}' ||
           ch == L'"';
}

bool is_sentence_ender(wchar_t ch) {
    return ch == L'.' || ch == L'!' || ch == L'?';
}

bool is_ascii_alpha(wchar_t ch) {
    return (ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z');
}

bool is_safe_ascii_word(const std::string& s) {
    if (s.empty()) return false;
    for (unsigned char c : s) {
        const bool is_alpha = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        if (!is_alpha && c != '\'') return false;
    }
    if (ContextScorer::is_repeated_letter_word(s)) return false;
    return true;
}

void push_vk_tap_hkl(std::vector<INPUT>& inputs, WORD vk, HKL hkl) {
    INPUT down{};
    down.type = INPUT_KEYBOARD;
    down.ki.wVk = vk;
    down.ki.wScan = static_cast<WORD>(MapVirtualKeyExW(vk, MAPVK_VK_TO_VSC, hkl));
    down.ki.dwExtraInfo = INJECTED_MAGIC;

    INPUT up = down;
    up.ki.dwFlags = KEYEVENTF_KEYUP;

    inputs.push_back(down);
    inputs.push_back(up);
}

void push_unicode_tap(std::vector<INPUT>& inputs, wchar_t ch) {
    INPUT down{};
    down.type = INPUT_KEYBOARD;
    down.ki.wScan = static_cast<WORD>(ch);
    down.ki.dwFlags = KEYEVENTF_UNICODE;
    down.ki.dwExtraInfo = INJECTED_MAGIC;

    INPUT up = down;
    up.ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;

    inputs.push_back(down);
    inputs.push_back(up);
}

void push_smart_char(std::vector<INPUT>& inputs, wchar_t ch, HKL hkl) {
    const SHORT vk_info = VkKeyScanExW(ch, hkl);
    if (vk_info == -1) {
        push_unicode_tap(inputs, ch);
        return;
    }

    const WORD vk = static_cast<WORD>(LOBYTE(vk_info));
    const BYTE shift_state = HIBYTE(vk_info);
    if ((shift_state & 6) != 0) {
        push_unicode_tap(inputs, ch);
        return;
    }

    bool need_shift = (shift_state & 1) != 0;
    if (is_ascii_alpha(ch)) {
        const bool caps_on = (GetKeyState(VK_CAPITAL) & 0x0001) != 0;
        const bool want_upper = (ch >= L'A' && ch <= L'Z');
        need_shift = (want_upper != caps_on);
    }

    const bool user_shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
    if (need_shift && !user_shift) {
        INPUT shift_down{};
        shift_down.type = INPUT_KEYBOARD;
        shift_down.ki.wVk = VK_LSHIFT;
        shift_down.ki.wScan =
            static_cast<WORD>(MapVirtualKeyExW(VK_LSHIFT, MAPVK_VK_TO_VSC, hkl));
        shift_down.ki.dwExtraInfo = INJECTED_MAGIC;

        INPUT shift_up = shift_down;
        shift_up.ki.dwFlags = KEYEVENTF_KEYUP;

        inputs.push_back(shift_down);
        push_vk_tap_hkl(inputs, vk, hkl);
        inputs.push_back(shift_up);
    } else if (!need_shift && user_shift) {
        push_unicode_tap(inputs, ch);
    } else {
        push_vk_tap_hkl(inputs, vk, hkl);
    }
}

bool perform_undo() {
    LastCorrection lc = g_state.last_correction;
    g_state.last_correction.active = false;
    g_state.pending_commit.active = false;

    HWND fg = GetForegroundWindow();
    HKL hkl = fg ? GetKeyboardLayout(GetWindowThreadProcessId(fg, nullptr))
                 : GetKeyboardLayout(0);

    const size_t backspaces = lc.fixed.size() + lc.trailing_apos + 1;
    std::vector<INPUT> inputs;
    inputs.reserve((backspaces + lc.raw.size() + lc.trailing_apos + 1) * 4);

    for (size_t i = 0; i < backspaces; ++i) {
        push_vk_tap_hkl(inputs, VK_BACK, hkl);
    }
    for (char c : lc.raw) {
        push_smart_char(inputs, static_cast<wchar_t>(static_cast<unsigned char>(c)), hkl);
    }
    for (size_t i = 0; i < lc.trailing_apos; ++i) {
        push_smart_char(inputs, L'\'', hkl);
    }
    if (lc.delim_vk != 0) {
        push_vk_tap_hkl(inputs, lc.delim_vk, hkl);
    } else if (lc.delim_char != 0) {
        push_unicode_tap(inputs, lc.delim_char);
    }

    const UINT sent = SendInput(static_cast<UINT>(inputs.size()), inputs.data(),
                                sizeof(INPUT));
    if (sent == 0) {
        return false;
    }

    // Record persistent suppression and boost the original word in memory
    g_state.engine->profile.add_suppression(lc.raw, lc.fixed);
    g_state.engine->profile.learn_unigram(lc.raw, 2);

    // Restore context to the original word
    g_state.prev2 = lc.prev2;
    g_state.prev1 = lc.end_sentence ? "" : lc.raw;
    if (lc.end_sentence) g_state.prev2.clear();

    ++g_state.undos_count;
    record_history(L"UNDO: \"" + ascii_to_wide(lc.fixed) + L"\" -> \"" +
                   ascii_to_wide(lc.raw) + L"\" (suppressed)");
    return true;
}

bool handle_delimiter_and_maybe_replace(WORD delim_vk, wchar_t delim_char) {
    g_state.last_correction.active = false;
    flush_pending_commit();

    std::string raw = g_state.word_buf;
    const bool skip = g_state.skip_word;
    reset_word_only();

    const bool end_sentence = (delim_vk == VK_RETURN || delim_vk == VK_TAB ||
                               is_sentence_ender(delim_char));

    if (skip) {
        g_state.prev1.clear();
        g_state.prev2.clear();
        return false;
    }

    size_t trailing_apos = 0;
    while (!raw.empty() && raw.back() == '\'') {
        raw.pop_back();
        ++trailing_apos;
    }

    if (raw.empty()) {
        if (end_sentence) {
            g_state.prev1.clear();
            g_state.prev2.clear();
        }
        return false;
    }

    if (raw.size() < 2) {
        g_state.pending_commit = PendingCommit{true, g_state.prev2, g_state.prev1, raw};
        advance_context(raw, end_sentence);
        return false;
    }

    const std::string saved_prev1 = g_state.prev1;
    const std::string saved_prev2 = g_state.prev2;

    const std::string best =
        g_state.engine->scorer.choose_best(raw, saved_prev1, saved_prev2,
                                           g_state.engine->spell);

    if (best == raw || !is_safe_ascii_word(best)) {
        g_state.pending_commit = PendingCommit{true, saved_prev2, saved_prev1, raw};
        advance_context(raw, end_sentence);
        return false;
    }

    HWND fg = GetForegroundWindow();
    HKL hkl = fg ? GetKeyboardLayout(GetWindowThreadProcessId(fg, nullptr))
                 : GetKeyboardLayout(0);

    const size_t backspaces = raw.size() + trailing_apos;
    std::vector<INPUT> inputs;
    inputs.reserve((backspaces + best.size() + trailing_apos + 1) * 4);

    for (size_t i = 0; i < backspaces; ++i) {
        push_vk_tap_hkl(inputs, VK_BACK, hkl);
    }
    for (char c : best) {
        push_smart_char(inputs, static_cast<wchar_t>(static_cast<unsigned char>(c)), hkl);
    }
    for (size_t i = 0; i < trailing_apos; ++i) {
        push_smart_char(inputs, L'\'', hkl);
    }
    if (delim_vk != 0) {
        push_vk_tap_hkl(inputs, delim_vk, hkl);
    } else {
        push_unicode_tap(inputs, delim_char);
    }

    const UINT sent = SendInput(static_cast<UINT>(inputs.size()), inputs.data(),
                                sizeof(INPUT));
    if (sent == 0) {
        advance_context(raw, end_sentence);
        record_history(L"BLOCKED (0/" + std::to_wstring(inputs.size()) + L"): \"" +
                       ascii_to_wide(raw) + L"\" -> \"" + ascii_to_wide(best) + L"\"");
        return false;
    }

    // Arm Backspace Undo and defer learning until the next word passes cleanly
    g_state.last_correction = LastCorrection{
        true, raw, best, saved_prev1, saved_prev2,
        trailing_apos, delim_vk, delim_char, end_sentence
    };
    g_state.pending_commit = PendingCommit{true, saved_prev2, saved_prev1, best};

    advance_context(best, end_sentence);
    ++g_state.corrections_count;

    std::wstring entry = L"\"" + ascii_to_wide(raw) + L"\" -> \"" + ascii_to_wide(best) +
                         L"\" (" + std::to_wstring(sent) + L"/" +
                         std::to_wstring(inputs.size()) + L")";
    if (sent < inputs.size()) {
        entry += L" [PARTIAL]";
    }
    record_history(entry);
    return true;
}

LRESULT CALLBACK keyboard_proc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode != HC_ACTION || (wParam != WM_KEYDOWN && wParam != WM_SYSKEYDOWN)) {
        return CallNextHookEx(nullptr, nCode, wParam, lParam);
    }

    const auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);

    if ((kb->flags & LLKHF_INJECTED) != 0 || kb->dwExtraInfo == INJECTED_MAGIC) {
        return CallNextHookEx(nullptr, nCode, wParam, lParam);
    }

    if (g_state.paused || !g_state.engine) {
        return CallNextHookEx(nullptr, nCode, wParam, lParam);
    }

    HWND fg = GetForegroundWindow();
    if (fg != g_state.last_fg_hwnd) {
        g_state.last_fg_hwnd = fg;
        reset_all_context();
    }

    const DWORD vk = kb->vkCode;
    if (is_pure_modifier(vk)) {
        return CallNextHookEx(nullptr, nCode, wParam, lParam);
    }

    const bool shortcut_mod =
        (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0 ||
        (GetAsyncKeyState(VK_MENU) & 0x8000) != 0 ||
        (GetAsyncKeyState(VK_LWIN) & 0x8000) != 0 ||
        (GetAsyncKeyState(VK_RWIN) & 0x8000) != 0;
    if (shortcut_mod || wParam == WM_SYSKEYDOWN) {
        reset_all_context();
        return CallNextHookEx(nullptr, nCode, wParam, lParam);
    }

    if (vk == VK_BACK) {
        // Immediate Backspace after a replacement triggers Undo + suppression
        if (g_state.last_correction.active && g_state.word_buf.empty()) {
            if (perform_undo()) {
                return 1;
            }
            return CallNextHookEx(nullptr, nCode, wParam, lParam);
        }
        g_state.last_correction.active = false;
        if (!g_state.skip_word && !g_state.word_buf.empty()) {
            g_state.word_buf.pop_back();
        } else {
            reset_all_context();
        }
        return CallNextHookEx(nullptr, nCode, wParam, lParam);
    }

    // Any other physical key disarms Undo for the previous correction
    g_state.last_correction.active = false;

    if (is_navigation_boundary(vk)) {
        reset_all_context();
        return CallNextHookEx(nullptr, nCode, wParam, lParam);
    }

    if (vk == VK_RETURN || vk == VK_TAB || vk == VK_SPACE) {
        if (handle_delimiter_and_maybe_replace(static_cast<WORD>(vk),
                                               vk == VK_SPACE ? L' ' : 0)) {
            return 1;
        }
        return CallNextHookEx(nullptr, nCode, wParam, lParam);
    }

    std::array<BYTE, 256> kb_state{};
    GetKeyboardState(kb_state.data());
    if ((GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0) kb_state[VK_SHIFT] = 0x80;
    if ((GetAsyncKeyState(VK_LSHIFT) & 0x8000) != 0) kb_state[VK_LSHIFT] = 0x80;
    if ((GetAsyncKeyState(VK_RSHIFT) & 0x8000) != 0) kb_state[VK_RSHIFT] = 0x80;
    if ((GetKeyState(VK_CAPITAL) & 0x0001) != 0) kb_state[VK_CAPITAL] = 0x01;

    HKL hkl = fg ? GetKeyboardLayout(GetWindowThreadProcessId(fg, nullptr))
                 : GetKeyboardLayout(0);

    std::array<wchar_t, 4> out_buf{};
    const int chars = ToUnicodeEx(vk, kb->scanCode, kb_state.data(),
                                  out_buf.data(), static_cast<int>(out_buf.size()),
                                  0x4, hkl);

    if (chars < 0) {
        g_state.skip_word = true;
        g_state.word_buf.clear();
        return CallNextHookEx(nullptr, nCode, wParam, lParam);
    }
    if (chars != 1) {
        return CallNextHookEx(nullptr, nCode, wParam, lParam);
    }

    const wchar_t ch = out_buf[0];

    if (is_ascii_alpha(ch)) {
        if (!g_state.skip_word) {
            if (g_state.word_buf.size() < MAX_WORD_LEN) {
                g_state.word_buf.push_back(static_cast<char>(ch));
            } else {
                g_state.skip_word = true;
                g_state.word_buf.clear();
            }
        }
    } else if (ch == L'\'') {
        if (!g_state.skip_word && !g_state.word_buf.empty()) {
            if (g_state.word_buf.size() < MAX_WORD_LEN) {
                g_state.word_buf.push_back('\'');
            } else {
                g_state.skip_word = true;
                g_state.word_buf.clear();
            }
        }
    } else if (is_delimiter_char(ch)) {
        if (handle_delimiter_and_maybe_replace(0, ch)) {
            return 1;
        }
    } else if (ch == L'(' || ch == L'[' || ch == L'{') {
        reset_word_only();
    } else {
        g_state.skip_word = true;
        g_state.word_buf.clear();
    }

    return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

LRESULT CALLBACK mouse_proc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION &&
        (wParam == WM_LBUTTONDOWN || wParam == WM_RBUTTONDOWN || wParam == WM_MBUTTONDOWN)) {
        reset_all_context();
    }
    return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

fs::path get_exe_dir() {
    std::vector<wchar_t> buf(MAX_PATH);
    while (buf.size() <= 32768) {
        const DWORD len = GetModuleFileNameW(nullptr, buf.data(),
                                             static_cast<DWORD>(buf.size()));
        if (len == 0) return fs::current_path();
        if (len < buf.size()) {
            return fs::path(std::wstring(buf.data(), len)).parent_path();
        }
        buf.resize(buf.size() * 2);
    }
    return fs::current_path();
}

bool has_required_dictionaries(const fs::path& dir) {
    std::error_code ec;
    return fs::exists(dir / "frequency_dictionary_en_82_765.txt", ec) &&
           fs::exists(dir / "frequency_bigramdictionary_en_243_342.txt", ec);
}

fs::path find_data_dir() {
    const fs::path exe_dir = get_exe_dir();
    const std::array<fs::path, 3> candidates = {
        exe_dir / "data",
        exe_dir / ".." / "data",
        fs::current_path() / "data"
    };

    for (const fs::path& cand : candidates) {
        if (has_required_dictionaries(cand)) {
            std::error_code ec;
            fs::path resolved = fs::weakly_canonical(cand, ec);
            return ec ? cand : resolved;
        }
    }
    return {};
}

std::unique_ptr<Engine> load_engine(const fs::path& data_dir, std::wstring& err_out) {
    if (data_dir.empty()) {
        err_out = L"Could not locate the data\\ folder containing:\n"
                  L"  - frequency_dictionary_en_82_765.txt\n"
                  L"  - frequency_bigramdictionary_en_243_342.txt";
        return nullptr;
    }

    auto next = std::make_unique<Engine>();
    const auto t0 = std::chrono::steady_clock::now();

    const std::string unigram_path = (data_dir / "frequency_dictionary_en_82_765.txt").string();
    if (!next->vocab.load_unigrams(unigram_path)) {
        err_out = L"Failed to load unigram dictionary from:\n" +
                  (data_dir / "frequency_dictionary_en_82_765.txt").wstring();
        return nullptr;
    }

    next->spell.build_index(next->vocab);

    const std::string bigram_path =
        (data_dir / "frequency_bigramdictionary_en_243_342.txt").string();
    if (!next->scorer.load_bigrams(bigram_path)) {
        err_out = L"Failed to load bigram dictionary from:\n" +
                  (data_dir / "frequency_bigramdictionary_en_243_342.txt").wstring();
        return nullptr;
    }

    next->ignore_file_loaded =
        next->scorer.load_ignore_list((data_dir / "ignore.txt").string());
    next->profile_file_loaded =
        next->profile.load((data_dir / "user_profile.bin").string());
    next->scorer.set_user_profile(&next->profile);

    const auto t1 = std::chrono::steady_clock::now();
    next->load_ms = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
    return next;
}

HICON create_dot_icon(uint32_t fill_argb, bool& owns_out, LPCWSTR fallback_id) {
    constexpr int size = 16;
    std::array<uint32_t, size * size> color_pixels{};
    std::array<uint8_t, (size * size) / 8> mask_bits{};

    constexpr double center = (size - 1) * 0.5;
    constexpr double outer_r = 6.5;
    constexpr double inner_r = 5.0;
    constexpr uint32_t border_argb = 0xFF1E293Bu;

    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            const double d = std::hypot(x - center, y - center);
            if (d <= inner_r) {
                color_pixels[y * size + x] = fill_argb;
            } else if (d <= outer_r) {
                color_pixels[y * size + x] = border_argb;
            } else {
                color_pixels[y * size + x] = 0x00000000u;
                mask_bits[y * 2 + (x / 8)] |= static_cast<uint8_t>(0x80u >> (x % 8));
            }
        }
    }

    HBITMAP hbm_color = CreateBitmap(size, size, 1, 32, color_pixels.data());
    HBITMAP hbm_mask = CreateBitmap(size, size, 1, 1, mask_bits.data());
    if (!hbm_color || !hbm_mask) {
        if (hbm_color) DeleteObject(hbm_color);
        if (hbm_mask) DeleteObject(hbm_mask);
        owns_out = false;
        return LoadIconW(nullptr, fallback_id);
    }

    ICONINFO ii{};
    ii.fIcon = TRUE;
    ii.hbmMask = hbm_mask;
    ii.hbmColor = hbm_color;
    HICON icon = CreateIconIndirect(&ii);

    DeleteObject(hbm_color);
    DeleteObject(hbm_mask);

    if (!icon) {
        owns_out = false;
        return LoadIconW(nullptr, fallback_id);
    }

    owns_out = true;
    return icon;
}

void set_tray_tooltip() {
    const wchar_t* tip = g_state.paused
                             ? L"AutoCorrectDaemon - Paused (Ctrl+Alt+P)"
                             : L"AutoCorrectDaemon - Active (Ctrl+Alt+P)";
    std::wcsncpy(g_state.nid.szTip, tip, std::size(g_state.nid.szTip) - 1);
    g_state.nid.szTip[std::size(g_state.nid.szTip) - 1] = L'\0';
}

bool add_tray_icon(HWND hwnd) {
    g_state.nid = {};
    g_state.nid.cbSize = sizeof(NOTIFYICONDATAW);
    g_state.nid.hWnd = hwnd;
    g_state.nid.uID = TRAY_ICON_ID;
    g_state.nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    g_state.nid.uCallbackMessage = WM_TRAYICON;
    g_state.nid.hIcon = g_state.paused ? g_state.icon_paused : g_state.icon_active;
    set_tray_tooltip();

    g_state.tray_added = (Shell_NotifyIconW(NIM_ADD, &g_state.nid) != FALSE);
    return g_state.tray_added;
}

void update_tray_icon() {
    if (!g_state.tray_added) return;
    g_state.nid.uFlags = NIF_ICON | NIF_TIP;
    g_state.nid.hIcon = g_state.paused ? g_state.icon_paused : g_state.icon_active;
    set_tray_tooltip();
    Shell_NotifyIconW(NIM_MODIFY, &g_state.nid);
}

void cleanup_shell(HWND hwnd) {
    if (g_state.cleaned_up) return;
    g_state.cleaned_up = true;

    KillTimer(hwnd, TIMER_SAVE_PROFILE_ID);
    save_profile_if_dirty();

    if (g_state.keyboard_hook) {
        UnhookWindowsHookEx(g_state.keyboard_hook);
        g_state.keyboard_hook = nullptr;
    }
    if (g_state.mouse_hook) {
        UnhookWindowsHookEx(g_state.mouse_hook);
        g_state.mouse_hook = nullptr;
    }
    if (g_state.hotkey_registered) {
        UnregisterHotKey(hwnd, HOTKEY_PAUSE_ID);
        g_state.hotkey_registered = false;
    }
    if (g_state.tray_added) {
        Shell_NotifyIconW(NIM_DELETE, &g_state.nid);
        g_state.tray_added = false;
    }
    if (g_state.owns_icon_active && g_state.icon_active) {
        DestroyIcon(g_state.icon_active);
    }
    if (g_state.owns_icon_paused && g_state.icon_paused) {
        DestroyIcon(g_state.icon_paused);
    }
    g_state.icon_active = nullptr;
    g_state.icon_paused = nullptr;
}

void toggle_pause() {
    g_state.paused = !g_state.paused;
    reset_all_context();
    update_tray_icon();
}

void show_status_dialog(HWND hwnd) {
    std::wostringstream oss;
    oss << L"State: " << (g_state.paused ? L"Paused" : L"Active") << L"\n"
        << L"Mode: Milestone 3B (Live hook + Undo & Adaptive Profile)\n"
        << L"Hotkey (Ctrl+Alt+P): "
        << (g_state.hotkey_registered ? L"Registered" : L"Unavailable (already in use)")
        << L"\n"
        << L"Corrections this session: " << g_state.corrections_count << L"\n"
        << L"Undos this session: " << g_state.undos_count << L"\n\n"
        << L"Recent activity (newest first):\n";

    if (g_state.recent_history.empty()) {
        oss << L"  (none yet)\n";
    } else {
        for (const auto& line : g_state.recent_history) {
            oss << L"  - " << line << L"\n";
        }
    }

    oss << L"\n";
    if (g_state.engine) {
        oss << L"User profile (user_profile.bin):\n"
            << L"  Learned words: " << g_state.engine->profile.unigram_count()
            << L" | Bigrams: " << g_state.engine->profile.bigram_count()
            << L" | Trigrams: " << g_state.engine->profile.trigram_count() << L"\n"
            << L"  Active suppressions: " << g_state.engine->profile.suppression_count() << L"\n"
            << L"Custom ignore.txt: "
            << (g_state.engine->ignore_file_loaded ? L"Loaded" : L"Not found (built-in defaults active)")
            << L"\n"
            << L"Startup / reload time: " << g_state.engine->load_ms << L" ms\n"
            << L"Data folder:\n" << g_state.data_dir.wstring();
    } else {
        oss << L"Engine: Not loaded";
    }

    SetForegroundWindow(hwnd);
    MessageBoxW(hwnd, oss.str().c_str(), L"AutoCorrectDaemon - Status",
                MB_OK | MB_ICONINFORMATION);
}

void reload_dictionaries(HWND hwnd) {
    save_profile_if_dirty();
    if (g_state.data_dir.empty()) {
        g_state.data_dir = find_data_dir();
    }

    std::wstring err;
    auto next = load_engine(g_state.data_dir, err);
    SetForegroundWindow(hwnd);

    if (!next) {
        MessageBoxW(hwnd, err.c_str(), L"AutoCorrectDaemon - Reload Failed",
                    MB_OK | MB_ICONERROR);
        return;
    }

    g_state.engine = std::move(next);
    reset_all_context();

    std::wostringstream oss;
    oss << L"Reloaded dictionary (total count: "
        << g_state.engine->vocab.total_freq()
        << L") in " << g_state.engine->load_ms << L" ms.\n"
        << L"Profile loaded: "
        << (g_state.engine->profile_file_loaded ? L"Yes" : L"No (new profile will be created)")
        << L"\n"
        << L"Custom ignore.txt: "
        << (g_state.engine->ignore_file_loaded ? L"Loaded" : L"Not found (built-in defaults active)");
    MessageBoxW(hwnd, oss.str().c_str(), L"AutoCorrectDaemon - Reloaded",
                MB_OK | MB_ICONINFORMATION);
}

void show_tray_menu(HWND hwnd) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    AppendMenuW(menu, MF_STRING, IDM_TOGGLE_PAUSE,
                g_state.paused ? L"Resume Autocorrect\tCtrl+Alt+P"
                               : L"Pause Autocorrect\tCtrl+Alt+P");
    AppendMenuW(menu, MF_STRING, IDM_STATUS, L"Status / Stats...");
    AppendMenuW(menu, MF_STRING, IDM_OPEN_DATA_DIR, L"Open Data Folder");
    AppendMenuW(menu, MF_STRING, IDM_RELOAD, L"Reload Profile / Dictionaries");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_EXIT, L"Exit");

    POINT pt{};
    GetCursorPos(&pt);

    SetForegroundWindow(hwnd);
    const UINT cmd = static_cast<UINT>(TrackPopupMenu(
        menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON | TPM_BOTTOMALIGN,
        pt.x, pt.y, 0, hwnd, nullptr));
    PostMessageW(hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);

    switch (cmd) {
        case IDM_TOGGLE_PAUSE:
            toggle_pause();
            break;
        case IDM_STATUS:
            show_status_dialog(hwnd);
            break;
        case IDM_OPEN_DATA_DIR:
            if (!g_state.data_dir.empty()) {
                ShellExecuteW(hwnd, L"open", g_state.data_dir.c_str(), nullptr, nullptr,
                              SW_SHOWNORMAL);
            }
            break;
        case IDM_RELOAD:
            reload_dictionaries(hwnd);
            break;
        case IDM_EXIT:
            DestroyWindow(hwnd);
            break;
        default:
            break;
    }
}

LRESULT CALLBACK window_proc(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
    if (g_state.taskbar_created_msg != 0 && uMsg == g_state.taskbar_created_msg) {
        add_tray_icon(hwnd);
        return 0;
    }

    switch (uMsg) {
        case WM_TRAYICON:
            if (lParam == WM_RBUTTONUP || lParam == WM_CONTEXTMENU) {
                show_tray_menu(hwnd);
                return 0;
            }
            if (lParam == WM_LBUTTONDBLCLK) {
                toggle_pause();
                return 0;
            }
            break;

        case WM_HOTKEY:
            if (wParam == HOTKEY_PAUSE_ID) {
                toggle_pause();
                return 0;
            }
            break;

        case WM_TIMER:
            if (wParam == TIMER_SAVE_PROFILE_ID) {
                save_profile_if_dirty();
                return 0;
            }
            break;

        case WM_ENDSESSION:
            if (wParam == TRUE) {
                cleanup_shell(hwnd);
                return 0;
            }
            break;

        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;

        case WM_DESTROY:
            cleanup_shell(hwnd);
            PostQuitMessage(0);
            return 0;

        default:
            break;
    }

    return DefWindowProcW(hwnd, uMsg, wParam, lParam);
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, PWSTR pCmdLine,
                    int nCmdShow) {
    (void)hPrevInstance;
    (void)pCmdLine;
    (void)nCmdShow;

    HANDLE mutex = CreateMutexW(nullptr, TRUE, MUTEX_NAME);
    if (!mutex) {
        MessageBoxW(nullptr, L"Failed to create single-instance mutex.",
                    L"AutoCorrectDaemon", MB_OK | MB_ICONERROR);
        return 1;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(mutex);
        MessageBoxW(nullptr,
                    L"AutoCorrectDaemon is already running in the system tray.",
                    L"AutoCorrectDaemon", MB_OK | MB_ICONINFORMATION);
        return 0;
    }

    g_state.data_dir = find_data_dir();
    std::wstring load_err;
    g_state.engine = load_engine(g_state.data_dir, load_err);
    if (!g_state.engine) {
        MessageBoxW(nullptr, load_err.c_str(), L"AutoCorrectDaemon - Startup Error",
                    MB_OK | MB_ICONERROR);
        CloseHandle(mutex);
        return 1;
    }

    g_state.taskbar_created_msg = RegisterWindowMessageW(L"TaskbarCreated");

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = window_proc;
    wc.hInstance = hInstance;
    wc.lpszClassName = WINDOW_CLASS_NAME;

    if (!RegisterClassExW(&wc)) {
        MessageBoxW(nullptr, L"Failed to register window class.",
                    L"AutoCorrectDaemon", MB_OK | MB_ICONERROR);
        CloseHandle(mutex);
        return 1;
    }

    HWND hwnd = CreateWindowExW(0, WINDOW_CLASS_NAME, L"AutoCorrectDaemon",
                                WS_OVERLAPPED, 0, 0, 0, 0, nullptr, nullptr,
                                hInstance, nullptr);
    if (!hwnd) {
        MessageBoxW(nullptr, L"Failed to create hidden daemon window.",
                    L"AutoCorrectDaemon", MB_OK | MB_ICONERROR);
        CloseHandle(mutex);
        return 1;
    }

    g_state.icon_active = create_dot_icon(0xFF22C55Eu, g_state.owns_icon_active,
                                          IDI_APPLICATION);
    g_state.icon_paused = create_dot_icon(0xFFF59E0Bu, g_state.owns_icon_paused,
                                          IDI_WARNING);

    if (!add_tray_icon(hwnd)) {
        MessageBoxW(hwnd, L"Failed to add icon to the Windows system tray.",
                    L"AutoCorrectDaemon", MB_OK | MB_ICONERROR);
        cleanup_shell(hwnd);
        DestroyWindow(hwnd);
        CloseHandle(mutex);
        return 1;
    }

    g_state.hotkey_registered =
        (RegisterHotKey(hwnd, HOTKEY_PAUSE_ID, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'P') !=
         FALSE);
    if (!g_state.hotkey_registered) {
        MessageBoxW(hwnd,
                    L"Could not register Ctrl+Alt+P (another app may already be using it).\n"
                    L"You can still pause/resume from the system tray menu.",
                    L"AutoCorrectDaemon - Hotkey Warning", MB_OK | MB_ICONWARNING);
    }

    SetTimer(hwnd, TIMER_SAVE_PROFILE_ID, SAVE_INTERVAL_MS, nullptr);

    g_state.keyboard_hook = SetWindowsHookExW(WH_KEYBOARD_LL, keyboard_proc, hInstance, 0);
    if (!g_state.keyboard_hook) {
        MessageBoxW(hwnd, L"Failed to install global keyboard hook.",
                    L"AutoCorrectDaemon - Hook Error", MB_OK | MB_ICONERROR);
        cleanup_shell(hwnd);
        DestroyWindow(hwnd);
        CloseHandle(mutex);
        return 1;
    }

    g_state.mouse_hook = SetWindowsHookExW(WH_MOUSE_LL, mouse_proc, hInstance, 0);

    MSG msg{};
    BOOL ret = 0;
    while ((ret = GetMessageW(&msg, nullptr, 0, 0)) != 0) {
        if (ret == -1) break;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    cleanup_shell(hwnd);
    CloseHandle(mutex);
    return static_cast<int>(msg.wParam);
}
