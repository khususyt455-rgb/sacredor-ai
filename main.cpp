#define NOMINMAX
#include <windows.h>
#include <winhttp.h>
#include <d3d9.h>
#include <string>
#include <sstream>
#include <vector>
#include <thread>
#include <atomic>
#include <mutex>
#include <queue>
#include <algorithm>
#include <fstream>
#include <cstdio>
#include <cstring>
#include <cctype>
#include "MinHook.h"
#include "imgui.h"
#include "imgui_impl_dx9.h"
#include "imgui_impl_win32.h"

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "d3d9.lib")

// ==========================================
// STRUKTUR OFFSET PER VERSI SA-MP
// ==========================================
struct SampOffsets {
    const char* name;
    DWORD netGamePtr;
    DWORD chatPtr;
    DWORD inputPtr;
    DWORD addEntry;
    DWORD sendCmd;
    DWORD sendChat;
};

// Default SA-MP 0.3.DL-R1 (EP: 0xFDB60)
// Catatan: Semua offset bisa dioverride via AutoTranslate.ini bagian [Offsets]
static SampOffsets g_Offsets = {
    "0.3.DL-R1",
    0x2ACA24, // CNetGame*
    0x2ACA10, // CChat*
    0x2ACA14, // CInput*
    0x67650,  // CChat::AddEntry (5 args __thiscall)
    0x69340,  // CInput::Send
    0x5860    // CLocalPlayer::Chat (dapat diubah via .ini bila berbeda)
};

// ==========================================
// STATE & KONFIGURASI
// ==========================================
enum class TranslateStyle {
    OFF,
    GANGSTER,
    FORMAL,
    BIKER,
    FACTION
};

enum class ActionType {
    SEND_CHAT,
    SEND_CMD,
    LOCAL_MSG
};

struct QueuedAction {
    ActionType type;
    void* chatThisPtr;
    DWORD color;
    std::string text;
};

HMODULE g_hModule = nullptr;
std::string g_IniPath;
std::string g_LogPath;
std::mutex g_LogMutex;

std::atomic<bool> g_Running(true);
std::atomic<bool> g_MenuOpen(false);
std::atomic<bool> g_ImGuiInit(false);
std::atomic<TranslateStyle> g_CurrentStyle(TranslateStyle::OFF);

std::mutex g_QueueMutex;
std::queue<QueuedAction> g_SendQueue;

std::mutex g_ConfigMutex;
std::string g_ApiKey = "gsk_MASUKKAN_API_KEY_GROQ_ANDA_DISINI";
std::string g_Model  = "llama-3.1-8b-instant";
char g_ApiKeyBuf[256] = { 0 };
bool g_ShowKey = false;
int  g_ModelIdx = 0;

bool g_HasCodSmp = false;
bool g_HasSampAddon = false;
bool g_SendChatHooked = false;
bool g_SendCmdHooked = false;

DWORD g_SampBase = 0;
HWND  g_GameHwnd = nullptr;
IDirect3DDevice9* g_MainDevice = nullptr;
WNDPROC oWndProc = nullptr;
bool g_IsUnicodeWnd = false;

// Typedef fungsi SA-MP & D3D9
typedef void(__thiscall* tSendChat)(void* thisPtr, const char* szText);
typedef void(__thiscall* tSendCmd)(void* thisPtr, const char* szCmd);
typedef void(__thiscall* tAddEntry)(void* thisPtr, int nType, const char* szText, const char* szPrefix, DWORD textColor, DWORD prefixColor);
typedef HRESULT(APIENTRY* tEndScene)(IDirect3DDevice9*);
typedef HRESULT(APIENTRY* tReset)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);

tSendChat oSendChat = nullptr;
tSendCmd  oSendCmd  = nullptr;
tEndScene oEndScene = nullptr;
tReset    oReset    = nullptr;

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

// ==========================================
// LOGGER & MEMORY SAFETY HELPERS (PURE POD)
// ==========================================
void WriteLog(const std::string& msg) {
    if (g_LogPath.empty()) return;
    std::lock_guard<std::mutex> lock(g_LogMutex);
    std::ofstream f(g_LogPath, std::ios::app);
    if (!f.is_open()) return;
    SYSTEMTIME st;
    GetLocalTime(&st);
    char ts[32];
    snprintf(ts, sizeof(ts), "[%02d:%02d:%02d] ", st.wHour, st.wMinute, st.wSecond);
    f << ts << msg << "\n";
}

bool IsValidPtr(const void* ptr) {
    if (!ptr) return false;
    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery(ptr, &mbi, sizeof(mbi)) == 0) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    return true;
}

bool IsExecutablePtr(const void* ptr) {
    if (!ptr) return false;
    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery(ptr, &mbi, sizeof(mbi)) == 0) return false;
    if (mbi.State != MEM_COMMIT) return false;
    const DWORD execFlags = PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    return (mbi.Protect & execFlags) != 0;
}

bool SafeReadDword(DWORD addr, DWORD* outVal) {
    __try {
        if (!IsValidPtr((const void*)addr)) return false;
        *outVal = *(DWORD*)addr;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeReadByte(DWORD addr, BYTE* outVal) {
    __try {
        if (!IsExecutablePtr((const void*)addr)) return false;
        *outVal = *(BYTE*)addr;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeCallAddEntry(tAddEntry fn, void* pChat, int nType, const char* szText, const char* szPrefix, DWORD textColor, DWORD prefixColor) {
    __try {
        fn(pChat, nType, szText, szPrefix, textColor, prefixColor);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeCallSendCmd(tSendCmd fn, void* pInput, const char* szCmd) {
    __try {
        fn(pInput, szCmd);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeCallSendChat(tSendChat fn, void* pLocalPlayer, const char* szText) {
    __try {
        fn(pLocalPlayer, szText);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

DWORD GetModuleEntryPoint(DWORD base) {
    __try {
        if (!IsValidPtr((const void*)base)) return 0;
        auto dos = (PIMAGE_DOS_HEADER)base;
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
        auto nt = (PIMAGE_NT_HEADERS)(base + dos->e_lfanew);
        if (!IsValidPtr(nt) || nt->Signature != IMAGE_NT_SIGNATURE) return 0;
        return nt->OptionalHeader.AddressOfEntryPoint;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

// ==========================================
// KONFIGURASI (.INI)
// ==========================================
void InitPaths() {
    char path[MAX_PATH] = { 0 };
    GetModuleFileNameA(g_hModule, path, MAX_PATH);
    std::string dir(path);
    size_t slash = dir.find_last_of("\\/");
    if (slash != std::string::npos) dir = dir.substr(0, slash + 1);
    g_IniPath = dir + "AutoTranslate.ini";
    g_LogPath = dir + "AutoTranslate.log";
}

DWORD ReadHexOffset(const char* key, DWORD defaultVal) {
    char buf[64] = { 0 };
    GetPrivateProfileStringA("Offsets", key, "", buf, sizeof(buf), g_IniPath.c_str());
    if (buf[0] == '\0') return defaultVal;
    unsigned long val = 0;
    if (sscanf_s(buf, "%lx", &val) == 1 && val > 0) return (DWORD)val;
    return defaultVal;
}

void SaveConfig() {
    std::lock_guard<std::mutex> lock(g_ConfigMutex);
    WritePrivateProfileStringA("Config", "ApiKey", g_ApiKey.c_str(), g_IniPath.c_str());
    WritePrivateProfileStringA("Config", "Model", g_Model.c_str(), g_IniPath.c_str());
}

void LoadConfig(bool applyOffsetOverrides) {
    std::ifstream check(g_IniPath);
    bool exists = check.good();
    check.close();

    if (!exists) {
        WritePrivateProfileStringA("Config", "ApiKey", g_ApiKey.c_str(), g_IniPath.c_str());
        WritePrivateProfileStringA("Config", "Model", g_Model.c_str(), g_IniPath.c_str());
        WritePrivateProfileStringA("Offsets", "SendChat", "", g_IniPath.c_str());
        WritePrivateProfileStringA("Offsets", "SendCmd", "", g_IniPath.c_str());
        WritePrivateProfileStringA("Offsets", "AddEntry", "", g_IniPath.c_str());
    }

    char keyBuf[256] = { 0 };
    char modelBuf[128] = { 0 };
    GetPrivateProfileStringA("Config", "ApiKey", g_ApiKey.c_str(), keyBuf, sizeof(keyBuf), g_IniPath.c_str());
    GetPrivateProfileStringA("Config", "Model", g_Model.c_str(), modelBuf, sizeof(modelBuf), g_IniPath.c_str());

    {
        std::lock_guard<std::mutex> lock(g_ConfigMutex);
        if (keyBuf[0] != '\0') g_ApiKey = keyBuf;
        if (modelBuf[0] != '\0') g_Model = modelBuf;
        strncpy_s(g_ApiKeyBuf, g_ApiKey.c_str(), sizeof(g_ApiKeyBuf) - 1);
        g_ModelIdx = (g_Model.find("70b") != std::string::npos) ? 1 : 0;
    }

    if (applyOffsetOverrides) {
        g_Offsets.sendChat = ReadHexOffset("SendChat", g_Offsets.sendChat);
        g_Offsets.sendCmd  = ReadHexOffset("SendCmd",  g_Offsets.sendCmd);
        g_Offsets.addEntry = ReadHexOffset("AddEntry", g_Offsets.addEntry);
    }
}

void DetectSampVersionAndMods() {
    DWORD ep = GetModuleEntryPoint(g_SampBase);
    if (ep == 0xFDB60) {
        g_Offsets = { "0.3.DL-R1", 0x2ACA24, 0x2ACA10, 0x2ACA14, 0x67650, 0x69340, 0x5860 };
    } else if (ep == 0xCC4D0) {
        g_Offsets = { "0.3.7-R3", 0x26E8DC, 0x26E8C8, 0x26E8CC, 0x67460, 0x69190, 0x5820 };
    } else if (ep == 0x31DF13) {
        g_Offsets = { "0.3.7-R1", 0x21A0F8, 0x21A0E4, 0x21A0E8, 0x64010, 0x65C60, 0x57F0 };
    } else {
        char buf[128];
        snprintf(buf, sizeof(buf), "Unknown samp.dll EP=0x%lX, using 0.3.DL-R1 defaults.", ep);
        WriteLog(buf);
    }

    g_HasCodSmp = (GetModuleHandleA("codsmp.asi") != nullptr) || (GetModuleHandleA("CODSMP.asi") != nullptr);
    g_HasSampAddon = (GetModuleHandleA("samp_addon.asi") != nullptr) ||
                     (GetModuleHandleA("samp.asi") != nullptr) ||
                     (GetModuleHandleA("audio.asi") != nullptr);

    char msg[256];
    snprintf(msg, sizeof(msg), "SA-MP detected: %s (EP=0x%lX) | CODSMP=%s | Addon=%s",
             g_Offsets.name, ep, g_HasCodSmp ? "YES" : "NO", g_HasSampAddon ? "YES" : "NO");
    WriteLog(msg);
}

// ==========================================
// SA-MP HELPERS
// ==========================================
void AddClientMessage(DWORD colorARGB, const char* text) {
    if (!g_SampBase || !text || text[0] == '\0') return;
    DWORD pChat = 0;
    if (!SafeReadDword(g_SampBase + g_Offsets.chatPtr, &pChat) || !pChat) return;

    auto fn = (tAddEntry)(g_SampBase + g_Offsets.addEntry);
    if (!IsExecutablePtr((const void*)fn)) return;

    // CHAT_TYPE_DEBUG = 8 (mencetak langsung text tanpa prefix)
    if (!SafeCallAddEntry(fn, (void*)pChat, 8, text, "", colorARGB, 0)) {
        WriteLog("WARNING: Exception caught in SafeCallAddEntry!");
    }
}

void EnqueueLocalMsg(DWORD colorARGB, const std::string& text) {
    std::lock_guard<std::mutex> lock(g_QueueMutex);
    g_SendQueue.push({ ActionType::LOCAL_MSG, nullptr, colorARGB, text });
}

std::string ToLowerSafe(const std::string& s) {
    std::string out = s;
    for (char& c : out) c = (char)std::tolower((unsigned char)c);
    return out;
}

std::string Trim(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && (unsigned char)s[start] <= ' ') start++;
    size_t end = s.size();
    while (end > start && (unsigned char)s[end - 1] <= ' ') end--;
    return s.substr(start, end - start);
}

std::string SanitizeOutput(std::string s, size_t maxLen) {
    for (char& c : s) {
        if (c == '\r' || c == '\n' || c == '\t') c = ' ';
        else if ((unsigned char)c < 0x20) c = ' ';
    }
    s = Trim(s);
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
        s = Trim(s.substr(1, s.size() - 2));
    }
    if (s.size() > maxLen) {
        s.resize(maxLen);
    }
    return s;
}

std::string GetStyleName(TranslateStyle style) {
    switch (style) {
        case TranslateStyle::GANGSTER: return "Gangster";
        case TranslateStyle::FORMAL:   return "Formal";
        case TranslateStyle::BIKER:    return "Biker";
        case TranslateStyle::FACTION:  return "Faction";
        default:                       return "OFF";
    }
}

std::string GetStylePrompt(TranslateStyle style) {
    switch (style) {
        case TranslateStyle::GANGSTER: return "Translate the input into natural, concise English using South Central/Los Santos street gangster slang (e.g., homie, dawg, ain't, finna). Max 110 characters. Output ONLY the translated text without quotes or explanations.";
        case TranslateStyle::FORMAL:   return "Translate the input into concise, polite, formal English. Max 110 characters. Output ONLY the translated text without quotes or explanations.";
        case TranslateStyle::BIKER:    return "Translate the input into concise, rugged English using motorcycle club/biker slang (e.g., brother, prospect, iron, road). Max 110 characters. Output ONLY the translated text without quotes or explanations.";
        case TranslateStyle::FACTION:  return "Translate the input into concise, disciplined official/tactical English suitable for LEO/faction roleplay. Max 110 characters. Output ONLY the translated text without quotes or explanations.";
        default:                       return "Translate into concise natural English. Output ONLY the translated text without quotes.";
    }
}

// ==========================================
// JSON & GROQ API (WINHTTP)
// ==========================================
std::string EscapeJson(const std::string& s) {
    std::ostringstream o;
    for (unsigned char c : s) {
        switch (c) {
            case '"':  o << "\\\""; break;
            case '\\': o << "\\\\"; break;
            case '\b': o << "\\b";  break;
            case '\f': o << "\\f";  break;
            case '\n': o << "\\n";  break;
            case '\r': o << "\\r";  break;
            case '\t': o << "\\t";  break;
            default:
                if (c >= 0x20) o << c;
                else o << ' ';
                break;
        }
    }
    return o.str();
}

std::string ExtractJsonFieldAfter(const std::string& json, size_t startPos, const char* key) {
    std::string pattern = std::string("\"") + key + "\"";
    size_t pos = json.find(pattern, startPos);
    if (pos == std::string::npos) return "";
    pos = json.find(':', pos + pattern.size());
    if (pos == std::string::npos) return "";
    pos = json.find('"', pos + 1);
    if (pos == std::string::npos) return "";
    pos++;

    std::string out;
    bool escaped = false;
    for (size_t i = pos; i < json.size(); ++i) {
        char c = json[i];
        if (escaped) {
            if (c == 'n' || c == 't') out.push_back(' ');
            else if (c != 'r') out.push_back(c);
            escaped = false;
        } else if (c == '\\') {
            escaped = true;
        } else if (c == '"') {
            break;
        } else {
            out.push_back(c);
        }
    }
    return out;
}

std::string TranslateText(const std::string& input, TranslateStyle style, size_t maxLen) {
    if (style == TranslateStyle::OFF || input.empty()) return input;

    std::string apiKey, model;
    {
        std::lock_guard<std::mutex> lock(g_ConfigMutex);
        apiKey = g_ApiKey;
        model = g_Model;
    }

    if (apiKey.empty() || apiKey.find("MASUKKAN_API_KEY") != std::string::npos) {
        EnqueueLocalMsg(0xFFFFAA00, "[ATranslate] API Key Groq belum diisi! Atur di /tmenu atau AutoTranslate.ini");
        return SanitizeOutput(input, maxLen);
    }

    HINTERNET hSession = WinHttpOpen(L"SAMPAutoTranslate/2.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) return input;
    WinHttpSetTimeouts(hSession, 4000, 4000, 4000, 7000);

    HINTERNET hConnect = WinHttpConnect(hSession, L"api.groq.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!hConnect) { WinHttpCloseHandle(hSession); return input; }

    HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"POST", L"/openai/v1/chat/completions", nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!hRequest) { WinHttpCloseHandle(hConnect); WinHttpCloseHandle(hSession); return input; }

    std::string body = R"({"model":")" + EscapeJson(model) +
        R"(","messages":[{"role":"system","content":")" + EscapeJson(GetStylePrompt(style)) +
        R"("},{"role":"user","content":")" + EscapeJson(input) +
        R"("}],"temperature":0.6,"max_tokens":120})";

    std::wstring wKey(apiKey.begin(), apiKey.end());
    std::wstring headers = L"Content-Type: application/json\r\nAuthorization: Bearer " + wKey + L"\r\n";

    BOOL ok = WinHttpSendRequest(hRequest, headers.c_str(), (DWORD)-1L, (LPVOID)body.c_str(), (DWORD)body.size(), (DWORD)body.size(), 0);
    DWORD statusCode = 0;
    std::string response;

    if (ok && WinHttpReceiveResponse(hRequest, nullptr)) {
        DWORD statusSize = sizeof(statusCode);
        WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusSize, WINHTTP_NO_HEADER_INDEX);

        DWORD dwSize = 0;
        do {
            WinHttpQueryDataAvailable(hRequest, &dwSize);
            if (!dwSize) break;
            std::vector<char> buffer(dwSize + 1, 0);
            DWORD dwDownloaded = 0;
            if (WinHttpReadData(hRequest, buffer.data(), dwSize, &dwDownloaded)) {
                response.append(buffer.data(), dwDownloaded);
            }
        } while (dwSize > 0);
    } else {
        WriteLog("Groq HTTP request failed (timeout/network).");
    }

    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);

    if (statusCode != 200) {
        char errLog[256];
        snprintf(errLog, sizeof(errLog), "Groq HTTP status=%lu", statusCode);
        WriteLog(errLog);
        if (statusCode == 401) {
            EnqueueLocalMsg(0xFFFF5555, "[ATranslate] API Key Groq tidak valid (HTTP 401).");
        } else if (statusCode == 429) {
            EnqueueLocalMsg(0xFFFFAA00, "[ATranslate] Rate limit Groq (HTTP 429), coba lagi sebentar.");
        }
        return SanitizeOutput(input, maxLen);
    }

    size_t choicesPos = response.find("\"choices\"");
    if (choicesPos == std::string::npos) return SanitizeOutput(input, maxLen);
    size_t msgPos = response.find("\"message\"", choicesPos);
    if (msgPos == std::string::npos) return SanitizeOutput(input, maxLen);

    std::string translated = SanitizeOutput(ExtractJsonFieldAfter(response, msgPos, "content"), maxLen);
    return translated.empty() ? SanitizeOutput(input, maxLen) : translated;
}

// ==========================================
// HOOKS: SENDCHAT & SENDCOMMAND
// ==========================================
void __fastcall Hook_SendChat(void* thisPtr, void* edx, const char* szText) {
    if (!szText || szText[0] == '\0') {
        if (oSendChat) SafeCallSendChat(oSendChat, thisPtr, szText);
        return;
    }

    TranslateStyle style = g_CurrentStyle.load();
    if (style != TranslateStyle::OFF) {
        std::string orig(szText);
        std::thread([thisPtr, orig, style]() {
            if (!g_Running.load()) return;
            std::string translated = TranslateText(orig, style, 120);
            std::lock_guard<std::mutex> lock(g_QueueMutex);
            g_SendQueue.push({ ActionType::SEND_CHAT, thisPtr, 0, translated });
        }).detach();
        return;
    }

    if (oSendChat) SafeCallSendChat(oSendChat, thisPtr, szText);
}

void __fastcall Hook_SendCmd(void* thisPtr, void* edx, const char* szCmd) {
    if (!szCmd) {
        if (oSendCmd) SafeCallSendCmd(oSendCmd, thisPtr, szCmd);
        return;
    }

    std::string cmdStr(szCmd);
    std::string trimmed = Trim(cmdStr);
    std::string lowerCmd = ToLowerSafe(trimmed);

    // Command: /tmenu
    if (lowerCmd == "/tmenu") {
        g_MenuOpen.store(!g_MenuOpen.load());
        return;
    }

    // Command: /atranslate [mode]
    if (lowerCmd == "/atranslate" || lowerCmd.rfind("/atranslate ", 0) == 0) {
        std::string arg = "";
        if (lowerCmd.size() > 12) arg = Trim(lowerCmd.substr(12));

        if (arg == "off") {
            g_CurrentStyle.store(TranslateStyle::OFF);
            AddClientMessage(0xFFFFAA00, "[ATranslate] Auto translate dimatikan.");
        } else if (arg == "gangster") {
            g_CurrentStyle.store(TranslateStyle::GANGSTER);
            AddClientMessage(0xFF00FF00, "[ATranslate] Mode aktif: Gangster");
        } else if (arg == "formal") {
            g_CurrentStyle.store(TranslateStyle::FORMAL);
            AddClientMessage(0xFF00FF00, "[ATranslate] Mode aktif: Formal");
        } else if (arg == "biker") {
            g_CurrentStyle.store(TranslateStyle::BIKER);
            AddClientMessage(0xFF00FF00, "[ATranslate] Mode aktif: Biker");
        } else if (arg == "faction") {
            g_CurrentStyle.store(TranslateStyle::FACTION);
            AddClientMessage(0xFF00FF00, "[ATranslate] Mode aktif: Faction");
        } else {
            AddClientMessage(0xFFFFFFFF, "Gunakan: /atranslate [gangster/formal/biker/faction/off]");
        }
        return;
    }

    // Intercept /me dan /do
    TranslateStyle style = g_CurrentStyle.load();
    if (style != TranslateStyle::OFF && (lowerCmd.rfind("/me ", 0) == 0 || lowerCmd.rfind("/do ", 0) == 0)) {
        std::string prefix = trimmed.substr(0, 4);
        std::string message = Trim(trimmed.substr(4));
        if (!message.empty()) {
            std::thread([prefix, message, style]() {
                if (!g_Running.load()) return;
                std::string translated = TranslateText(message, style, 114);
                std::lock_guard<std::mutex> lock(g_QueueMutex);
                g_SendQueue.push({ ActionType::SEND_CMD, nullptr, 0, prefix + translated });
            }).detach();
            return;
        }
    }

    if (oSendCmd) SafeCallSendCmd(oSendCmd, thisPtr, szCmd);
}

// ==========================================
// WNDPROC (AMAN UNTUK ADDON 2.6 & CODSMP)
// ==========================================
LRESULT CallOrigWndProc(HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
    return g_IsUnicodeWnd
        ? CallWindowProcW(oWndProc, hWnd, uMsg, wParam, lParam)
        : CallWindowProcA(oWndProc, hWnd, uMsg, wParam, lParam);
}

LRESULT CALLBACK Hook_WndProc(HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
    if (g_MenuOpen.load() && g_ImGuiInit.load()) {
        if (uMsg == WM_KEYDOWN && wParam == VK_ESCAPE) {
            g_MenuOpen.store(false);
            return 0;
        }
        if (uMsg == WM_SETCURSOR) {
            SetCursor(LoadCursor(nullptr, IDC_ARROW));
            return TRUE;
        }

        ImGui_ImplWin32_WndProcHandler(hWnd, uMsg, wParam, lParam);
        ImGuiIO& io = ImGui::GetIO();

        bool isMouseMsg = (uMsg >= WM_MOUSEFIRST && uMsg <= WM_MOUSELAST);
        bool isKeyMsg   = (uMsg == WM_KEYDOWN || uMsg == WM_KEYUP || uMsg == WM_CHAR || uMsg == WM_SYSKEYDOWN || uMsg == WM_SYSKEYUP);

        if (isMouseMsg && io.WantCaptureMouse) return 0;
        if (isKeyMsg && io.WantCaptureKeyboard) return 0;
    }

    return CallOrigWndProc(hWnd, uMsg, wParam, lParam);
}

// ==========================================
// MAIN THREAD QUEUE & DIRECTX 9 (ENDSCENE)
// ==========================================
void FlushSendQueue() {
    std::queue<QueuedAction> localQueue;
    {
        std::lock_guard<std::mutex> lock(g_QueueMutex);
        std::swap(localQueue, g_SendQueue);
    }

    while (!localQueue.empty()) {
        QueuedAction item = localQueue.front();
        localQueue.pop();

        if (item.type == ActionType::LOCAL_MSG) {
            AddClientMessage(item.color, item.text.c_str());
        } else if (item.type == ActionType::SEND_CMD && oSendCmd) {
            DWORD pInput = 0;
            if (SafeReadDword(g_SampBase + g_Offsets.inputPtr, &pInput) && pInput) {
                SafeCallSendCmd(oSendCmd, (void*)pInput, item.text.c_str());
            }
        } else if (item.type == ActionType::SEND_CHAT && oSendChat) {
            if (IsValidPtr(item.chatThisPtr)) {
                SafeCallSendChat(oSendChat, item.chatThisPtr, item.text.c_str());
            }
        }
    }
}

void RenderTranslateMenu() {
    bool open = true;
    ImGui::SetNextWindowSize(ImVec2(350, 325), ImGuiCond_FirstUseEver);
    if (ImGui::Begin("Auto-Translate (/tmenu)", &open, ImGuiWindowFlags_NoCollapse)) {
        TranslateStyle cur = g_CurrentStyle.load();
        ImGui::Text("Mode Aktif : %s", GetStyleName(cur).c_str());
        ImGui::Text("SA-MP      : %s | CODSMP: %s | Addon: %s",
                    g_Offsets.name,
                    g_HasCodSmp ? "ON" : "NO",
                    g_HasSampAddon ? "ON" : "NO");
        ImGui::Separator();

        if (ImGui::Button("OFF", ImVec2(-1, 24)))      g_CurrentStyle.store(TranslateStyle::OFF);
        if (ImGui::Button("Gangster", ImVec2(-1, 24))) g_CurrentStyle.store(TranslateStyle::GANGSTER);
        if (ImGui::Button("Formal", ImVec2(-1, 24)))   g_CurrentStyle.store(TranslateStyle::FORMAL);
        if (ImGui::Button("Biker", ImVec2(-1, 24)))    g_CurrentStyle.store(TranslateStyle::BIKER);
        if (ImGui::Button("Faction", ImVec2(-1, 24)))  g_CurrentStyle.store(TranslateStyle::FACTION);

        ImGui::Separator();
        ImGui::Text("Groq API Key:");
        ImGuiInputTextFlags keyFlags = g_ShowKey ? 0 : ImGuiInputTextFlags_Password;
        ImGui::SetNextItemWidth(-1);
        ImGui::InputText("##apikey", g_ApiKeyBuf, sizeof(g_ApiKeyBuf), keyFlags);
        ImGui::Checkbox("Tampilkan key", &g_ShowKey);

        const char* models[] = { "llama-3.1-8b-instant", "llama-3.3-70b-versatile" };
        ImGui::SetNextItemWidth(-1);
        ImGui::Combo("##model", &g_ModelIdx, models, 2);

        if (ImGui::Button("Simpan ke AutoTranslate.ini", ImVec2(-1, 24))) {
            {
                std::lock_guard<std::mutex> lock(g_ConfigMutex);
                g_ApiKey = g_ApiKeyBuf;
                g_Model = models[g_ModelIdx];
            }
            SaveConfig();
            AddClientMessage(0xFF00FF00, "[ATranslate] Pengaturan tersimpan ke AutoTranslate.ini");
        }

        ImGui::Separator();
        ImGui::TextWrapped("Chat hook: %s | Cmd hook: %s (ESC untuk tutup)",
                           g_SendChatHooked ? "OK" : "OFF",
                           g_SendCmdHooked ? "OK" : "OFF");
    }
    ImGui::End();

    if (!open) g_MenuOpen.store(false);
}

HRESULT APIENTRY Hook_EndScene(IDirect3DDevice9* pDevice) {
    if (!g_Running.load() || !oEndScene) return oEndScene ? oEndScene(pDevice) : D3D_OK;

    if (!g_MainDevice) {
        D3DDEVICE_CREATION_PARAMETERS params;
        if (SUCCEEDED(pDevice->GetCreationParameters(&params)) && params.hFocusWindow) {
            DWORD gtaHwndVal = 0;
            SafeReadDword(0xC97C1C, &gtaHwndVal);
            if (!gtaHwndVal || params.hFocusWindow == (HWND)gtaHwndVal) {
                g_MainDevice = pDevice;
                g_GameHwnd = params.hFocusWindow;
                g_IsUnicodeWnd = IsWindowUnicode(g_GameHwnd) != FALSE;
                oWndProc = (WNDPROC)(g_IsUnicodeWnd
                    ? SetWindowLongPtrW(g_GameHwnd, GWLP_WNDPROC, (LONG_PTR)Hook_WndProc)
                    : SetWindowLongPtrA(g_GameHwnd, GWLP_WNDPROC, (LONG_PTR)Hook_WndProc));

                ImGui::CreateContext();
                ImGuiIO& io = ImGui::GetIO();
                io.IniFilename = nullptr;
                io.LogFilename = nullptr;
                ImGui_ImplWin32_Init(g_GameHwnd);
                ImGui_ImplDX9_Init(pDevice);
                g_ImGuiInit.store(true);
                WriteLog("ImGui initialized on EndScene.");
            }
        }
    }

    if (pDevice == g_MainDevice) {
        FlushSendQueue();

        static bool s_prevMenuOpen = false;
        bool curOpen = g_MenuOpen.load();
        if (curOpen && !s_prevMenuOpen) {
            ClipCursor(nullptr);
        }
        s_prevMenuOpen = curOpen;

        if (g_ImGuiInit.load() && curOpen && pDevice->TestCooperativeLevel() == D3D_OK) {
            ImGui_ImplDX9_NewFrame();
            ImGui_ImplWin32_NewFrame();
            ImGui::NewFrame();
            ImGui::GetIO().MouseDrawCursor = true;

            RenderTranslateMenu();

            ImGui::EndFrame();
            ImGui::Render();
            ImGui_ImplDX9_RenderDrawData(ImGui::GetDrawData());
        } else if (g_ImGuiInit.load()) {
            ImGui::GetIO().MouseDrawCursor = false;
        }
    }

    return oEndScene(pDevice);
}

HRESULT APIENTRY Hook_Reset(IDirect3DDevice9* pDevice, D3DPRESENT_PARAMETERS* pPresentationParameters) {
    if (g_ImGuiInit.load() && pDevice == g_MainDevice) {
        ImGui_ImplDX9_InvalidateDeviceObjects();
    }
    HRESULT hr = oReset ? oReset(pDevice, pPresentationParameters) : D3DERR_INVALIDCALL;
    if (SUCCEEDED(hr) && g_ImGuiInit.load() && pDevice == g_MainDevice) {
        ImGui_ImplDX9_CreateDeviceObjects();
    }
    return hr;
}

// Ambil vtable asli d3d9.dll via dummy device (aman dari hook Addon/CODSMP/Overlay)
bool GetD3D9Addresses(void** outEndScene, void** outReset) {
    WNDCLASSEXA wc = { sizeof(WNDCLASSEXA), CS_CLASSDC, DefWindowProcA, 0L, 0L, GetModuleHandleA(nullptr), nullptr, nullptr, nullptr, nullptr, "ATDummyDX9", nullptr };
    RegisterClassExA(&wc);
    HWND hwnd = CreateWindowA("ATDummyDX9", "", WS_OVERLAPPEDWINDOW, 0, 0, 100, 100, nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) {
        UnregisterClassA("ATDummyDX9", wc.hInstance);
        return false;
    }

    IDirect3D9* pD3D = Direct3DCreate9(D3D_SDK_VERSION);
    if (!pD3D) {
        DestroyWindow(hwnd);
        UnregisterClassA("ATDummyDX9", wc.hInstance);
        return false;
    }

    D3DPRESENT_PARAMETERS d3dpp = {};
    d3dpp.Windowed = TRUE;
    d3dpp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    d3dpp.hDeviceWindow = hwnd;
    d3dpp.BackBufferFormat = D3DFMT_UNKNOWN;

    IDirect3DDevice9* pDummy = nullptr;
    HRESULT hr = pD3D->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd, D3DCREATE_SOFTWARE_VERTEXPROCESSING, &d3dpp, &pDummy);
    bool ok = false;
    if (SUCCEEDED(hr) && pDummy) {
        void** vTable = *(void***)pDummy;
        *outEndScene = vTable[42]; // EndScene
        *outReset    = vTable[16]; // Reset
        pDummy->Release();
        ok = true;
    }

    pD3D->Release();
    DestroyWindow(hwnd);
    UnregisterClassA("ATDummyDX9", wc.hInstance);
    return ok;
}

// ==========================================
// INITIALIZATION THREAD
// ==========================================
void MainThread(HMODULE hModule) {
    InitPaths();
    // Reset log setiap game dijalankan
    { std::ofstream f(g_LogPath, std::ios::trunc); }
    WriteLog("AutoTranslate.asi loaded.");

    while (g_Running.load() && (g_SampBase = (DWORD)GetModuleHandleA("samp.dll")) == 0) {
        Sleep(200);
    }
    if (!g_Running.load()) return;

    DetectSampVersionAndMods();
    LoadConfig(true);

    // Tunggu sampai CNetGame, CInput, dan CChat benar-benar siap (menghindari race dengan Addon 2.6 & CODSMP)
    DWORD pNetGame = 0, pInput = 0, pChat = 0;
    while (g_Running.load()) {
        SafeReadDword(g_SampBase + g_Offsets.netGamePtr, &pNetGame);
        SafeReadDword(g_SampBase + g_Offsets.inputPtr,   &pInput);
        SafeReadDword(g_SampBase + g_Offsets.chatPtr,    &pChat);
        if (pNetGame && pInput && pChat) break;
        Sleep(250);
    }
    Sleep(800); // beri waktu CODSMP & SA-MP Addon 2.6 menyelesaikan hook startup mereka
    if (!g_Running.load()) return;

    MH_STATUS mhInit = MH_Initialize();
    if (mhInit != MH_OK && mhInit != MH_ERROR_ALREADY_INITIALIZED) {
        WriteLog("FATAL: MH_Initialize failed.");
        return;
    }

    // Hook D3D9 EndScene & Reset
    void* pEndScene = nullptr;
    void* pReset = nullptr;
    if (!GetD3D9Addresses(&pEndScene, &pReset)) {
        WriteLog("Dummy D3D9 failed (mungkin exclusive fullscreen), fallback ke 0xC97C28...");
        DWORD devAddr = 0;
        while (g_Running.load() && (!SafeReadDword(0xC97C28, &devAddr) || !devAddr)) {
            Sleep(150);
        }
        if (devAddr && IsValidPtr((void*)devAddr)) {
            void** vTable = *(void***)devAddr;
            pEndScene = vTable[42];
            pReset    = vTable[16];
        }
    }

    if (pEndScene && pReset) {
        MH_STATUS s1 = MH_CreateHook(pEndScene, &Hook_EndScene, reinterpret_cast<LPVOID*>(&oEndScene));
        MH_STATUS s2 = MH_CreateHook(pReset,    &Hook_Reset,    reinterpret_cast<LPVOID*>(&oReset));
        char logBuf[160];
        snprintf(logBuf, sizeof(logBuf), "D3D9 Hook: EndScene=%p (st=%d) Reset=%p (st=%d)", pEndScene, (int)s1, pReset, (int)s2);
        WriteLog(logBuf);
    }

    // Hook CInput::Send
    DWORD sendCmdAddr = g_SampBase + g_Offsets.sendCmd;
    BYTE bCmd = 0;
    if (SafeReadByte(sendCmdAddr, &bCmd)) {
        MH_STATUS sc = MH_CreateHook((void*)sendCmdAddr, &Hook_SendCmd, reinterpret_cast<LPVOID*>(&oSendCmd));
        g_SendCmdHooked = (sc == MH_OK);
        char logBuf[160];
        snprintf(logBuf, sizeof(logBuf), "SendCmd Hook: addr=0x%lX firstByte=0x%02X status=%d", sendCmdAddr, bCmd, (int)sc);
        WriteLog(logBuf);
    } else {
        WriteLog("ERROR: SendCmd address not executable!");
    }

    // Hook CLocalPlayer::Chat
    DWORD sendChatAddr = g_SampBase + g_Offsets.sendChat;
    BYTE bChat = 0;
    if (SafeReadByte(sendChatAddr, &bChat)) {
        MH_STATUS sh = MH_CreateHook((void*)sendChatAddr, &Hook_SendChat, reinterpret_cast<LPVOID*>(&oSendChat));
        g_SendChatHooked = (sh == MH_OK);
        char logBuf[160];
        snprintf(logBuf, sizeof(logBuf), "SendChat Hook: addr=0x%lX firstByte=0x%02X status=%d", sendChatAddr, bChat, (int)sh);
        WriteLog(logBuf);
    } else {
        WriteLog("ERROR: SendChat address not executable!");
    }

    MH_STATUS en = MH_EnableHook(MH_ALL_HOOKS);
    char enBuf[64];
    snprintf(enBuf, sizeof(enBuf), "MH_EnableHook status=%d", (int)en);
    WriteLog(enBuf);
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved) {
    if (ul_reason_for_call == DLL_PROCESS_ATTACH) {
        g_hModule = hModule;
        DisableThreadLibraryCalls(hModule);
        CreateThread(nullptr, 0, (LPTHREAD_START_ROUTINE)MainThread, hModule, 0, nullptr);
    } else if (ul_reason_for_call == DLL_PROCESS_DETACH) {
        g_Running.store(false);
        if (g_GameHwnd && IsWindow(g_GameHwnd) && oWndProc) {
            if (g_IsUnicodeWnd) SetWindowLongPtrW(g_GameHwnd, GWLP_WNDPROC, (LONG_PTR)oWndProc);
            else SetWindowLongPtrA(g_GameHwnd, GWLP_WNDPROC, (LONG_PTR)oWndProc);
        }
        MH_DisableHook(MH_ALL_HOOKS);
        MH_Uninitialize();
    }
    return TRUE;
}
