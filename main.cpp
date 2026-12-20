#define NOMINMAX
#include <windows.h>
#include <winhttp.h>
#include <d3d9.h>
#include <cstdint>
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
#pragma comment(lib, "user32.lib")

#ifndef WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2
#define WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 0x00000800
#endif
#ifndef WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3
#define WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3 0x00002000
#endif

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
static SampOffsets g_Offsets = {
    "0.3.DL-R1",
    0x2ACA24, // CNetGame*
    0x2ACA10, // CChat*
    0x2ACA14, // CInput*
    0x67650,  // CChat::AddEntry (5 args __thiscall)
    0x69340,  // CInput::Send
    0x5860    // CLocalPlayer::Chat (fallback / auto-verified via scan)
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
std::atomic<bool> g_FetchingModels(false);
std::atomic<bool> g_ReduceVocatives(true);
std::atomic<TranslateStyle> g_CurrentStyle(TranslateStyle::OFF);

std::mutex g_QueueMutex;
std::queue<QueuedAction> g_SendQueue;

std::mutex g_ConfigMutex;
std::string g_ApiKey = "gsk_MASUKKAN_API_KEY_GROQ_ANDA_DISINI";
std::string g_Model  = "";
std::string g_LastStatus = "Siap. Pilih mode & model Groq.";
std::vector<std::string> g_FetchedModels;
char g_ApiKeyBuf[256] = { 0 };
char g_ModelBuf[128]  = { 0 };
bool g_ShowKey = false;

std::mutex g_HistoryMutex;
std::vector<std::string> g_RecentOutputs; // 3 output chat terakhir untuk anti-spam panggilan

bool g_HasCodSmp = false;
bool g_HasSampAddon = false;
bool g_SendChatHooked = false;
bool g_SendCmdHooked = false;
bool g_SetCursorPosHooked = false;
bool g_ClipCursorHooked = false;
bool g_SendChatIsCdecl = false;
DWORD g_HookedSendChatRva = 0;

DWORD g_SampBase = 0;
HWND  g_GameHwnd = nullptr;
IDirect3DDevice9* g_MainDevice = nullptr;
WNDPROC oWndProc = nullptr;
bool g_IsUnicodeWnd = false;
int g_LastCursorX = 0;
int g_LastCursorY = 0;

// Typedef fungsi SA-MP, D3D9, dan Win32
typedef void(__thiscall* tSendChatThis)(void* thisPtr, const char* szText);
typedef void(__cdecl* tSendChatCdecl)(const char* szText);
typedef void(__thiscall* tSendCmd)(void* thisPtr, const char* szCmd);
typedef void(__thiscall* tAddEntry)(void* thisPtr, int nType, const char* szText, const char* szPrefix, DWORD textColor, DWORD prefixColor);
typedef HRESULT(APIENTRY* tEndScene)(IDirect3DDevice9*);
typedef HRESULT(APIENTRY* tReset)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);
typedef BOOL(WINAPI* tSetCursorPos)(int X, int Y);
typedef BOOL(WINAPI* tClipCursor)(const RECT* lpRect);

tSendChatThis  oSendChatThis  = nullptr;
tSendChatCdecl oSendChatCdecl = nullptr;
tSendCmd       oSendCmd       = nullptr;
tEndScene      oEndScene      = nullptr;
tReset         oReset         = nullptr;
tSetCursorPos  oSetCursorPos  = nullptr;
tClipCursor    oClipCursor    = nullptr;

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

void SetLastStatus(const std::string& s) {
    std::lock_guard<std::mutex> lock(g_ConfigMutex);
    g_LastStatus = s;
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

bool SafeReadInt32(DWORD addr, int32_t* outVal) {
    __try {
        if (!IsValidPtr((const void*)addr)) return false;
        *outVal = *(int32_t*)addr;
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

bool SafeCopyCString(const char* src, char* dst, size_t dstSize) {
    if (!src || !dst || dstSize == 0) return false;
    dst[0] = '\0';
    __try {
        if (!IsValidPtr(src)) return false;
        for (size_t i = 0; i + 1 < dstSize; ++i) {
            char c = src[i];
            dst[i] = c;
            if (c == '\0') return true;
        }
        dst[dstSize - 1] = '\0';
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        dst[0] = '\0';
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

bool SafeCallSendChatThis(tSendChatThis fn, void* pLocalPlayer, const char* szText) {
    __try {
        fn(pLocalPlayer, szText);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeCallSendChatCdecl(tSendChatCdecl fn, const char* szText) {
    __try {
        fn(szText);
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

bool GetCodeSection(DWORD base, DWORD* outStart, DWORD* outSize) {
    __try {
        if (!IsValidPtr((const void*)base)) return false;
        auto dos = (PIMAGE_DOS_HEADER)base;
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
        auto nt = (PIMAGE_NT_HEADERS)(base + dos->e_lfanew);
        if (!IsValidPtr(nt) || nt->Signature != IMAGE_NT_SIGNATURE) return false;

        IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
        for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
            if (strncmp((const char*)sec[i].Name, ".text", 5) == 0) {
                *outStart = base + sec[i].VirtualAddress;
                *outSize  = sec[i].Misc.VirtualSize;
                return (*outSize > 16);
            }
        }
        *outStart = base + nt->OptionalHeader.BaseOfCode;
        *outSize  = nt->OptionalHeader.SizeOfCode;
        return (*outSize > 16);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// ==========================================
// STRING & KONFIGURASI (.INI)
// ==========================================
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

std::string SanitizeToken(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (unsigned char c : raw) {
        if (c > ' ' && c < 0x7F && c != '"' && c != '\'') out.push_back((char)c);
    }
    return out;
}

bool IsWordChar(char c) {
    unsigned char u = (unsigned char)c;
    return std::isalnum(u) != 0 || c == '\'';
}

bool ContainsWordCI(const std::string& lowerText, const char* word) {
    size_t wlen = strlen(word);
    if (wlen == 0 || lowerText.size() < wlen) return false;
    size_t pos = 0;
    while ((pos = lowerText.find(word, pos)) != std::string::npos) {
        bool leftOk  = (pos == 0) || !IsWordChar(lowerText[pos - 1]);
        bool rightOk = (pos + wlen >= lowerText.size()) || !IsWordChar(lowerText[pos + wlen]);
        if (leftOk && rightOk) return true;
        pos += wlen;
    }
    return false;
}

void RecordRecentOutput(const std::string& text) {
    std::lock_guard<std::mutex> lock(g_HistoryMutex);
    g_RecentOutputs.push_back(ToLowerSafe(text));
    if (g_RecentOutputs.size() > 3) {
        g_RecentOutputs.erase(g_RecentOutputs.begin());
    }
}

std::vector<std::string> GetRecentBannedVocatives() {
    static const char* kVocatives[] = {
        "homie", "homies", "dawg", "dog", "fool", "fools", "ese", "cuz", "cuh",
        "bro", "bruh", "brah", "brother", "brothers", "fam", "dude", "man",
        "pal", "buddy", "mate", "boss", "chief", "sir", "ma'am", "madam",
        "partner", "officer", "yo"
    };

    std::vector<std::string> snapshot;
    {
        std::lock_guard<std::mutex> lock(g_HistoryMutex);
        snapshot = g_RecentOutputs;
    }

    std::vector<std::string> banned;
    for (const char* voc : kVocatives) {
        for (const std::string& line : snapshot) {
            if (ContainsWordCI(line, voc)) {
                banned.emplace_back(voc);
                break;
            }
        }
    }
    return banned;
}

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
    std::string apiKey, model;
    {
        std::lock_guard<std::mutex> lock(g_ConfigMutex);
        apiKey = g_ApiKey;
        model  = g_Model;
    }
    WritePrivateProfileStringA("Config", "ApiKey", apiKey.c_str(), g_IniPath.c_str());
    WritePrivateProfileStringA("Config", "Model", model.c_str(), g_IniPath.c_str());
    WritePrivateProfileStringA("Config", "ReduceVocatives", g_ReduceVocatives.load() ? "1" : "0", g_IniPath.c_str());
}

void LoadConfig(DWORD* outSendChatOverride) {
    std::ifstream check(g_IniPath);
    bool exists = check.good();
    check.close();

    if (!exists) {
        WritePrivateProfileStringA("Config", "ApiKey", g_ApiKey.c_str(), g_IniPath.c_str());
        WritePrivateProfileStringA("Config", "Model", g_Model.c_str(), g_IniPath.c_str());
        WritePrivateProfileStringA("Config", "ReduceVocatives", "1", g_IniPath.c_str());
        WritePrivateProfileStringA("Offsets", "SendChat", "", g_IniPath.c_str());
        WritePrivateProfileStringA("Offsets", "SendCmd", "", g_IniPath.c_str());
        WritePrivateProfileStringA("Offsets", "AddEntry", "", g_IniPath.c_str());
    }

    char keyBuf[256] = { 0 };
    char modelBuf[128] = { 0 };
    GetPrivateProfileStringA("Config", "ApiKey", g_ApiKey.c_str(), keyBuf, sizeof(keyBuf), g_IniPath.c_str());
    GetPrivateProfileStringA("Config", "Model", g_Model.c_str(), modelBuf, sizeof(modelBuf), g_IniPath.c_str());
    int reduceVoc = GetPrivateProfileIntA("Config", "ReduceVocatives", 1, g_IniPath.c_str());
    g_ReduceVocatives.store(reduceVoc != 0);

    std::string cleanKey   = SanitizeToken(keyBuf);
    std::string cleanModel = SanitizeToken(modelBuf);

    {
        std::lock_guard<std::mutex> lock(g_ConfigMutex);
        g_ApiKey = cleanKey;
        g_Model  = cleanModel;
        strncpy_s(g_ApiKeyBuf, g_ApiKey.c_str(), sizeof(g_ApiKeyBuf) - 1);
        strncpy_s(g_ModelBuf, g_Model.c_str(), sizeof(g_ModelBuf) - 1);
    }

    g_Offsets.sendCmd  = ReadHexOffset("SendCmd",  g_Offsets.sendCmd);
    g_Offsets.addEntry = ReadHexOffset("AddEntry", g_Offsets.addEntry);
    if (outSendChatOverride) {
        *outSendChatOverride = ReadHexOffset("SendChat", 0);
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
    snprintf(msg, sizeof(msg), "SA-MP detected: %s (base=0x%lX EP=0x%lX) | CODSMP=%s | Addon=%s",
             g_Offsets.name, g_SampBase, ep, g_HasCodSmp ? "YES" : "NO", g_HasSampAddon ? "YES" : "NO");
    WriteLog(msg);
}

// Cari & log seluruh target CALL di sekitar CInput::Send (diagnostik aman)
DWORD ResolveSendChatAddress(DWORD sendCmdAddr, DWORD overrideOffset, bool* outIsCdecl) {
    *outIsCdecl = false;
    if (overrideOffset != 0) {
        char buf[128];
        snprintf(buf, sizeof(buf), "SendChat override from INI: RVA=0x%lX", overrideOffset);
        WriteLog(buf);
        return g_SampBase + overrideOffset;
    }

    DWORD codeStart = 0, codeSize = 0;
    if (!GetCodeSection(g_SampBase, &codeStart, &codeSize)) {
        WriteLog("GetCodeSection failed, using default SendChat offset.");
        return g_SampBase + g_Offsets.sendChat;
    }

    DWORD bestAddr = 0;
    DWORD bestScore = 0;
    bool bestCdecl = false;
    std::vector<DWORD> loggedRvas;

    for (DWORD i = 0; i + 5 < codeSize; ++i) {
        DWORD addr = codeStart + i;
        BYTE op = 0;
        if (!SafeReadByte(addr, &op) || op != 0xE8) continue;

        int32_t rel = 0;
        if (!SafeReadInt32(addr + 1, &rel)) continue;
        DWORD target = (DWORD)((intptr_t)(addr + 5) + rel);
        if (target != sendCmdAddr) continue;

        char foundBuf[128];
        snprintf(foundBuf, sizeof(foundBuf), "Found CALL CInput::Send at RVA 0x%lX", addr - g_SampBase);
        WriteLog(foundBuf);

        DWORD scanBegin = (addr > codeStart + 0x120) ? (addr - 0x120) : codeStart;
        DWORD scanEnd   = (addr + 0x120 < codeStart + codeSize - 8) ? (addr + 0x120) : (codeStart + codeSize - 8);

        for (DWORD p = scanBegin; p < scanEnd; ++p) {
            BYTE op2 = 0;
            if (!SafeReadByte(p, &op2) || op2 != 0xE8) continue;
            int32_t rel2 = 0;
            if (!SafeReadInt32(p + 1, &rel2)) continue;
            DWORD cand = (DWORD)((intptr_t)(p + 5) + rel2);
            if (cand <= g_SampBase || cand >= codeStart + codeSize) continue;
            DWORD candRva = cand - g_SampBase;
            if (cand == sendCmdAddr || candRva == g_Offsets.addEntry || candRva < 0x1000) continue;

            BYTE b0 = 0, b1 = 0, b2 = 0, f0 = 0, f6 = 0;
            SafeReadByte(p + 5, &b0);
            SafeReadByte(p + 6, &b1);
            SafeReadByte(p + 7, &b2);
            SafeReadByte(cand, &f0);
            SafeReadByte(cand + 6, &f6);
            if (f0 == 0xC3) continue;

            bool isCdecl = (b0 == 0x83 && b1 == 0xC4 && b2 == 0x04);
            int dist = (int)(p - addr);

            if (std::find(loggedRvas.begin(), loggedRvas.end(), candRva) == loggedRvas.end()) {
                loggedRvas.push_back(candRva);
                char logBuf[160];
                snprintf(logBuf, sizeof(logBuf),
                         "Scan CALL target: RVA=0x%lX dist=%+d cdecl=%d first=0x%02X",
                         candRva, dist, isCdecl ? 1 : 0, f0);
                WriteLog(logBuf);
            }

            if (candRva < 0x4000 || candRva > 0x9000 || f6 == 0xC3) continue;

            DWORD score = 100;
            if (candRva == g_Offsets.sendChat) score += 1000;
            if (candRva >= 0x5000 && candRva <= 0x6500) score += 200;
            int absDist = dist < 0 ? -dist : dist;
            if (absDist < 200) score += (200 - absDist);

            if (score > bestScore) {
                bestScore = score;
                bestAddr  = cand;
                bestCdecl = isCdecl;
            }
        }
    }

    if (bestAddr != 0) {
        *outIsCdecl = bestCdecl;
        char selBuf[128];
        snprintf(selBuf, sizeof(selBuf), "Selected SendChat RVA=0x%lX (cdecl=%d)", bestAddr - g_SampBase, bestCdecl ? 1 : 0);
        WriteLog(selBuf);
        return bestAddr;
    }

    char fbBuf[128];
    snprintf(fbBuf, sizeof(fbBuf), "No SendChat caller candidate in 0x4000..0x9000, fallback RVA=0x%lX", g_Offsets.sendChat);
    WriteLog(fbBuf);
    return g_SampBase + g_Offsets.sendChat;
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

    if (!SafeCallAddEntry(fn, (void*)pChat, 8, text, "", colorARGB, 0)) {
        WriteLog("WARNING: Exception caught in SafeCallAddEntry!");
    }
}

void EnqueueLocalMsg(DWORD colorARGB, const std::string& text) {
    std::lock_guard<std::mutex> lock(g_QueueMutex);
    g_SendQueue.push({ ActionType::LOCAL_MSG, nullptr, colorARGB, text });
}

std::string StripThinkTags(const std::string& s) {
    std::string out = s;
    while (true) {
        size_t start = out.find("<think>");
        if (start == std::string::npos) break;
        size_t end = out.find("</think>", start);
        if (end == std::string::npos) {
            out.erase(start);
            break;
        }
        out.erase(start, (end + 8) - start);
    }
    return out;
}

std::string NormalizeForSamp(const std::string& input) {
    std::string out;
    out.reserve(input.size());
    for (size_t i = 0; i < input.size(); ++i) {
        unsigned char c = (unsigned char)input[i];
        if (c == 0xE2 && i + 2 < input.size()) {
            unsigned char c1 = (unsigned char)input[i + 1];
            unsigned char c2 = (unsigned char)input[i + 2];
            if (c1 == 0x80 && (c2 == 0x98 || c2 == 0x99)) { out.push_back('\''); i += 2; continue; }
            if (c1 == 0x80 && (c2 == 0x9C || c2 == 0x9D)) { out.push_back('"');  i += 2; continue; }
            if (c1 == 0x80 && (c2 == 0x93 || c2 == 0x94)) { out.push_back('-');  i += 2; continue; }
            if (c1 == 0x80 && c2 == 0xA6)                 { out += "...";        i += 2; continue; }
        }
        if (c == '\r' || c == '\n' || c == '\t') out.push_back(' ');
        else if (c >= 0x20 && c < 0x7F) out.push_back((char)c);
        else if (c == 0xC2 && i + 1 < input.size() && (unsigned char)input[i + 1] == 0xA0) {
            out.push_back(' ');
            ++i;
        }
    }
    return out;
}

std::string SanitizeOutput(std::string s, size_t maxLen) {
    s = StripThinkTags(s);
    s = Trim(NormalizeForSamp(s));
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

void SetMode(TranslateStyle style, const char* source) {
    g_CurrentStyle.store(style);
    std::string name = GetStyleName(style);
    WriteLog(std::string("Mode changed -> ") + name + " (" + source + ")");
    if (style == TranslateStyle::OFF) {
        AddClientMessage(0xFFFFAA00, "[ATranslate] Auto translate dimatikan.");
    } else {
        AddClientMessage(0xFF00FF00, (std::string("[ATranslate] Mode aktif: ") + name).c_str());
    }
}

// ==========================================
// PROMPT ENGINEERING (SLANG-TO-SLANG + ANTI SPAM PANGGILAN)
// ==========================================
std::string GetStylePrompt(TranslateStyle style, const char* rpPrefix, bool reduceVocatives, const std::vector<std::string>& recentBanned) {
    std::string pfx = rpPrefix ? ToLowerSafe(Trim(rpPrefix)) : "";

    std::string prompt;
    prompt += "You are a GTA SA-MP roleplay translator from Indonesian (including slang, abbreviations, regional/street terms, and mixed Indo-English) into natural English matching the assigned persona.\n";
    prompt += "Indonesian slang & shorthand guide:\n";
    prompt += "- Pronouns: gw/gua/gue/ane/w=I/me, lu/lo/elu/ente/u=you, doi=he/she/partner, org/org2=person/people.\n";
    prompt += "- Shortcuts: ga/gak/gk/kagak/nggak/kaga=not, udh/udah/dah=already, blm/belom=not yet, yg=that, dgn/sm=with, dr=from, trs/trus=then, lg=currently/again, skrg=now, bsk=tomorrow, kmrn=yesterday, bgt/bngt/parah=very, aj/aja=just, doang/cma/cuma=only, ntar/tar=later, dpt=get, msh=still, gmn=how, knp=why, dmn=where, emg/emang=really, bkn=not, jgn=don't, krn/karna=because, tp/tapi=but, jd=so/become, bs=can, mw/mau=want, pny=have, liat=see, tau/tw=know, bikin=make, pake=use/wear, nyari=look for, mbl=car, mtr=motorcycle, tmn=friend, duit/fulus/cuan=money/cash.\n";
    prompt += "- Slang/idioms: kuy/skuy/gas/gaskeun/hayu=let's go, mager=too lazy/drained, gabut=bored/idle, santuy/santai/selow/kalem=chill/relax, cabut/balik/cus=leave/head out, otw=on the way, nongki/nongkrong=hang out, mampir=drop by, kicep=quiet/stunned, kepo=nosy, baper=taking it personally, sotoy=know-it-all, songong/tengil/belagu=cocky/arrogant, bacot/cerewet/ngoceh=running your mouth/talking too much, ribut/gelud=fight/altercation, begal/palak/malak=rob/jack/extort, nyenggol=bump/mess with, cepu=snitch, bucin=obsessed, gacor=on fire/running great, boncos/bokek/kere/tipis=broke/short on cash, caper=attention-seeking, julid=hating/gossiping, halu=delusional, gaje=nonsense, gercep=move fast, ambyar/ancur=messed up/ruined, mantap/mantul/gokil=solid/awesome, yoi/sip/siap/aman=alright/got it, anjir/njir/anjay/buset=damn/whoa (tone cue), wkwk/wk=laugh.\n";
    prompt += "- Particles (nih, tuh, deh, dong, sih, lah, kek, mah, kan, ya): reflect their attitude naturally; never translate them literally.\n";
    prompt += "- Preserve proper nouns, character names, IDs, street/place names, vehicle models, and $ amounts accurately.\n";
    prompt += "- Translate slang meaning into the matching English slang/register below — never translate literally.\n";
    prompt += "- If input is already English, rewrite it smoothly to match the assigned slang/register.\n";

    switch (style) {
        case TranslateStyle::GANGSTER:
            prompt += "Persona: Los Santos / South Central West Coast street gangster.\n";
            prompt += "Use authentic street verbs, rhythm, and contractions instead of nicknames: ain't, finna, tryna, boutta, lowkey, deadass, trippin', buggin', wildin', slide, bounce, dip, pull up, posted up, whip, bread/paper/stack, static/beef, yappin', runnin' your mouth, frontin', no cap, snitch, 12/feds, bet, word, straight up, beat.\n";
            prompt += "Examples (notice how natural they sound with NO nickname spam):\n";
            prompt += "\"wkwk santuy bre, gw cabut duluan ya\" -> \"Haha chill, I'm finna dip early.\"\n";
            prompt += "\"gaskeun lah jgn bacot doang\" -> \"Let's slide then, quit all that yappin'.\"\n";
            prompt += "\"songong bgt nih org\" -> \"They really be trippin' for no reason.\"\n";
            prompt += "\"mager bgt gw, duit jg lg tipis\" -> \"I'm too beat to move, and my bread lookin' thin.\"\n";
            prompt += "\"jgn cepu lu nanti ribut\" -> \"Don't go snitchin', ain't tryna catch extra static.\"\n";
            prompt += "\"otw nih tunggu bentar\" -> \"Boutta pull up, hold tight.\"\n";
            break;

        case TranslateStyle::FORMAL:
            prompt += "Persona: Polite, articulate, formal English.\n";
            prompt += "Convert all Indonesian slang into respectful, standard phrasing. NO slang, NO casual fillers, omit 'wkwk' or soften politely.\n";
            prompt += "Examples:\n";
            prompt += "\"wkwk santuy bre, gw cabut duluan ya\" -> \"No worries at all. I will take my leave now.\"\n";
            prompt += "\"gaskeun lah jgn bacot doang\" -> \"Let us proceed instead of merely talking about it.\"\n";
            prompt += "\"songong bgt nih org\" -> \"That person is acting rather arrogant.\"\n";
            prompt += "\"mager bgt gw, duit jg lg tipis\" -> \"I am quite fatigued, and my finances are tight right now.\"\n";
            prompt += "\"ntar aja gw kabarin lg\" -> \"I will update you shortly.\"\n";
            prompt += "\"otw nih tunggu bentar\" -> \"I am on my way. Please hold on a moment.\"\n";
            break;

        case TranslateStyle::BIKER:
            prompt += "Persona: Rugged outlaw motorcycle club (MC) biker.\n";
            prompt += "Express biker vibe through gritty phrasing and road slang instead of repeating titles: ain't, gonna, fixin' to, hell, damn, hittin' the road, roll out, iron/sled/hog/scoot (bike), cage (car), blacktop, beat as hell, tore up, turnin' wrenches, flappin' your gums, shootin' the breeze, posted up, reckon, flat broke, scratch/green, scrap, fair enough, right on, no skin off my back.\n";
            prompt += "Examples:\n";
            prompt += "\"wkwk santuy bre, gw cabut duluan ya\" -> \"Heh take it easy, I'm hittin' the road early.\"\n";
            prompt += "\"gaskeun lah jgn bacot doang\" -> \"Let's roll out then, quit flappin' your gums.\"\n";
            prompt += "\"motor gw rusak parah nih\" -> \"My iron's tore up real bad.\"\n";
            prompt += "\"mager bgt gw, duit jg lg tipis\" -> \"Beat as hell right now, and scratch is runnin' dry.\"\n";
            prompt += "\"nongki dmn nih ntar malem?\" -> \"Where we posted up tonight?\"\n";
            prompt += "\"otw nih tunggu bentar\" -> \"Rollin' your way now, sit tight.\"\n";
            break;

        case TranslateStyle::FACTION:
            prompt += "Persona: Disciplined, concise official/tactical English for LEO, EMS, or government faction roleplay.\n";
            prompt += "Convert slang into calm, clear, professional wording (en route, stand by, acknowledged, understood, negative, altercation, disturbance, individual, uncooperative, signing off, resume, fatigued, limited funds). NO street slang and NO 'wkwk'. Vary acknowledgments naturally instead of repeating 'copy' every line.\n";
            prompt += "Examples:\n";
            prompt += "\"wkwk santuy bre, gw cabut duluan ya\" -> \"Understood, no issue. I am heading out early.\"\n";
            prompt += "\"otw lokasi bre, aman\" -> \"En route to the location now.\"\n";
            prompt += "\"ada yg ribut di deket sini\" -> \"There is a disturbance occurring nearby.\"\n";
            prompt += "\"songong bgt nih org\" -> \"This individual is being uncooperative and disrespectful.\"\n";
            prompt += "\"cabut dulu gw, lanjut besok\" -> \"Signing off for now. We will resume tomorrow.\"\n";
            prompt += "\"gaskeun lah jgn bacot doang\" -> \"Let us execute now and avoid unnecessary talk.\"\n";
            break;

        default:
            prompt += "Persona: Natural everyday English matching the casual/neutral level of the input.\n";
            break;
    }

    if (reduceVocatives) {
        prompt += "STRICT VOCATIVE RULE: Do NOT spam or inject forms of address/nicknames such as homie, dawg, fool, ese, cuz, bro, bruh, brother, fam, man, dude, pal, buddy, boss, chief, sir, ma'am, partner, officer, or starting fillers like 'Yo,'.\n";
        prompt += "Casual Indonesian address words (bre, bro, ngab, cuy, coy, bang, lur, pak, bos) are usually just filler — DROP them by default and let tone/slang carry the vibe.\n";
        if (!recentBanned.empty()) {
            prompt += "Do NOT use ANY of these recently used words in this reply: ";
            for (size_t i = 0; i < recentBanned.size(); ++i) {
                if (i > 0) prompt += ", ";
                prompt += recentBanned[i];
            }
            prompt += ".\n";
        }
    }

    if (pfx == "/me") {
        prompt += "Format: GTA RP /me action. Start directly with a lowercase 3rd-person present verb (e.g., 'grabs...', 'leans...', 'checks...'). No first-person 'I', no greetings/vocatives, subtle matching tone in word choice only, and DO NOT include '/me' in output.\n";
    } else if (pfx == "/do") {
        prompt += "Format: GTA RP /do scene/condition description. Clear 3rd-person English describing visible state or result. No spoken slang fillers or vocatives, and DO NOT include '/do' in output.\n";
    } else {
        prompt += "Format: Direct in-character spoken dialogue.\n";
    }

    prompt += "Constraint: Max 110 characters. Output ONLY the final translated text without quotes, notes, or explanations.";
    return prompt;
}

// ==========================================
// JSON & GROQ API (WINHTTP + TLS 1.2/1.3)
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

int HexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::string ExtractJsonStringAfter(const std::string& json, size_t startPos, const char* key, size_t* outEndPos = nullptr) {
    std::string pattern = std::string("\"") + key + "\"";
    size_t pos = json.find(pattern, startPos);
    if (pos == std::string::npos) return "";
    pos = json.find(':', pos + pattern.size());
    if (pos == std::string::npos) return "";
    pos++;
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' || json[pos] == '\n')) pos++;
    if (pos >= json.size() || json[pos] != '"') return "";
    pos++;

    std::string out;
    bool escaped = false;
    size_t i = pos;
    for (; i < json.size(); ++i) {
        char c = json[i];
        if (escaped) {
            if (c == 'n' || c == 't') out.push_back(' ');
            else if (c == 'r' || c == 'b' || c == 'f') {}
            else if (c == 'u' && i + 4 < json.size()) {
                int h0 = HexVal(json[i + 1]);
                int h1 = HexVal(json[i + 2]);
                int h2 = HexVal(json[i + 3]);
                int h3 = HexVal(json[i + 4]);
                if (h0 >= 0 && h1 >= 0 && h2 >= 0 && h3 >= 0) {
                    uint32_t cp = (uint32_t)((h0 << 12) | (h1 << 8) | (h2 << 4) | h3);
                    if (cp == 0x2018 || cp == 0x2019) out.push_back('\'');
                    else if (cp == 0x201C || cp == 0x201D) out.push_back('"');
                    else if (cp == 0x2013 || cp == 0x2014) out.push_back('-');
                    else if (cp == 0x2026) out += "...";
                    else if (cp == 0x00A0) out.push_back(' ');
                    else if (cp >= 0x20 && cp < 0x7F) out.push_back((char)cp);
                    i += 4;
                }
            } else {
                out.push_back(c);
            }
            escaped = false;
        } else if (c == '\\') {
            escaped = true;
        } else if (c == '"') {
            if (outEndPos) *outEndPos = i + 1;
            break;
        } else {
            out.push_back(c);
        }
    }
    return out;
}

bool PerformGroqHttp(const wchar_t* method, const wchar_t* path, const std::string& apiKey,
                     const std::string& body, DWORD* outStatus, DWORD* outErr, std::string* outResponse) {
    *outStatus = 0;
    *outErr = 0;
    outResponse->clear();

    HINTERNET hSession = WinHttpOpen(L"Mozilla/5.0 SAMPAutoTranslate/2.3",
                                     WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                     WINHTTP_NO_PROXY_NAME,
                                     WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) { *outErr = GetLastError(); return false; }

    DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
    if (!WinHttpSetOption(hSession, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols))) {
        protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
        WinHttpSetOption(hSession, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols));
    }
    WinHttpSetTimeouts(hSession, 5000, 5000, 5000, 8000);

    HINTERNET hConnect = WinHttpConnect(hSession, L"api.groq.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!hConnect) { *outErr = GetLastError(); WinHttpCloseHandle(hSession); return false; }

    HINTERNET hRequest = WinHttpOpenRequest(hConnect, method, path, nullptr, WINHTTP_NO_REFERER,
                                            WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!hRequest) {
        *outErr = GetLastError();
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return false;
    }

    std::wstring wKey(apiKey.begin(), apiKey.end());
    std::wstring headers = body.empty()
        ? (L"Accept: application/json\r\nAuthorization: Bearer " + wKey + L"\r\n")
        : (L"Content-Type: application/json\r\nAccept: application/json\r\nAuthorization: Bearer " + wKey + L"\r\n");

    LPVOID pBody = body.empty() ? WINHTTP_NO_REQUEST_DATA : (LPVOID)body.c_str();
    DWORD bodyLen = body.empty() ? 0 : (DWORD)body.size();

    BOOL ok = WinHttpSendRequest(hRequest, headers.c_str(), (DWORD)-1L, pBody, bodyLen, bodyLen, 0);
    if (ok && WinHttpReceiveResponse(hRequest, nullptr)) {
        DWORD statusSize = sizeof(*outStatus);
        WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, outStatus, &statusSize, WINHTTP_NO_HEADER_INDEX);

        DWORD dwSize = 0;
        do {
            WinHttpQueryDataAvailable(hRequest, &dwSize);
            if (!dwSize) break;
            std::vector<char> buffer(dwSize + 1, 0);
            DWORD dwDownloaded = 0;
            if (WinHttpReadData(hRequest, buffer.data(), dwSize, &dwDownloaded)) {
                outResponse->append(buffer.data(), dwDownloaded);
            }
        } while (dwSize > 0);
    } else {
        *outErr = GetLastError();
    }

    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return (*outStatus != 0);
}

std::vector<std::string> ParseModelIds(const std::string& json) {
    std::vector<std::string> primary, other;
    size_t searchPos = json.find("\"data\"");
    if (searchPos == std::string::npos) searchPos = 0;

    while (searchPos < json.size()) {
        size_t nextPos = 0;
        std::string id = SanitizeToken(ExtractJsonStringAfter(json, searchPos, "id", &nextPos));
        if (nextPos == 0 || id.empty()) break;
        searchPos = nextPos;

        std::string lower = ToLowerSafe(id);
        if (lower == "list" || lower == "model") continue;
        if (std::find(primary.begin(), primary.end(), id) != primary.end() ||
            std::find(other.begin(), other.end(), id) != other.end()) continue;

        bool nonChat = (lower.find("whisper") != std::string::npos ||
                        lower.find("tts") != std::string::npos ||
                        lower.find("orpheus") != std::string::npos ||
                        lower.find("playai") != std::string::npos ||
                        lower.find("guard") != std::string::npos);
        if (nonChat) other.push_back(id);
        else primary.push_back(id);
    }

    std::sort(primary.begin(), primary.end());
    std::sort(other.begin(), other.end());
    primary.insert(primary.end(), other.begin(), other.end());
    return primary;
}

void FetchGroqModelsAsync(const std::string& apiKey) {
    if (g_FetchingModels.exchange(true)) return;

    std::thread([apiKey]() {
        struct Guard {
            ~Guard() { g_FetchingModels.store(false); }
        } guard;

        if (!g_Running.load()) return;
        std::string cleanKey = SanitizeToken(apiKey);
        if (cleanKey.empty() || cleanKey.find("MASUKKAN_API_KEY") != std::string::npos) {
            SetLastStatus("Error: Isi API Key Groq dulu sebelum mengambil model.");
            EnqueueLocalMsg(0xFFFFAA00, "[ATranslate] Isi API Key Groq dulu sebelum ambil model.");
            return;
        }

        DWORD statusCode = 0, lastErr = 0;
        std::string response;
        PerformGroqHttp(L"GET", L"/openai/v1/models", cleanKey, "", &statusCode, &lastErr, &response);

        if (statusCode != 200) {
            std::string apiErr = ExtractJsonStringAfter(response, 0, "message");
            char errLog[320];
            if (statusCode == 0) {
                snprintf(errLog, sizeof(errLog), "Ambil model gagal (winhttp err=%lu).", lastErr);
            } else {
                snprintf(errLog, sizeof(errLog), "Groq /models HTTP %lu: %s", statusCode, apiErr.empty() ? "unknown" : apiErr.c_str());
            }
            WriteLog(errLog);
            SetLastStatus(errLog);
            EnqueueLocalMsg(0xFFFF5555, std::string("[ATranslate] ") + errLog);
            return;
        }

        std::vector<std::string> models = ParseModelIds(response);
        if (models.empty()) {
            WriteLog("Groq /models HTTP 200 tetapi daftar model kosong.");
            SetLastStatus("Tidak ada model ditemukan untuk API key ini.");
            EnqueueLocalMsg(0xFFFFAA00, "[ATranslate] Daftar model Groq kosong untuk API key ini.");
            return;
        }

        std::string joined;
        for (size_t i = 0; i < models.size(); ++i) {
            if (i > 0) joined += ", ";
            joined += models[i];
        }
        WriteLog("Groq models (" + std::to_string(models.size()) + "): " + joined);

        {
            std::lock_guard<std::mutex> lock(g_ConfigMutex);
            g_FetchedModels = models;
            g_LastStatus = "Ditemukan " + std::to_string(models.size()) + " model! Pilih di dropdown lalu klik Simpan.";
        }
        EnqueueLocalMsg(0xFF00FF00, "[ATranslate] Berhasil ambil " + std::to_string(models.size()) + " model dari Groq. Pilih di /tmenu!");
    }).detach();
}

std::string TranslateText(const std::string& input, TranslateStyle style, size_t maxLen, bool* outSuccess = nullptr, const char* rpPrefix = "") {
    if (outSuccess) *outSuccess = false;
    if (style == TranslateStyle::OFF || input.empty()) return input;

    std::string apiKey, model;
    {
        std::lock_guard<std::mutex> lock(g_ConfigMutex);
        apiKey = g_ApiKey;
        model  = g_Model;
    }

    if (apiKey.empty() || apiKey.find("MASUKKAN_API_KEY") != std::string::npos) {
        SetLastStatus("Error: API Key Groq belum diisi.");
        EnqueueLocalMsg(0xFFFFAA00, "[ATranslate] API Key Groq belum diisi! Atur di /tmenu lalu klik Simpan.");
        return SanitizeOutput(input, maxLen);
    }

    if (model.empty()) {
        SetLastStatus("Error: Model belum dipilih. Klik 'Ambil Daftar Model dari Groq'.");
        EnqueueLocalMsg(0xFFFFAA00, "[ATranslate] Model belum dipilih! Klik Ambil Daftar Model di /tmenu.");
        return SanitizeOutput(input, maxLen);
    }

    bool reduceVoc = g_ReduceVocatives.load();
    bool isRpCmd = (rpPrefix && rpPrefix[0] != '\0');
    std::vector<std::string> banned = (reduceVoc && !isRpCmd) ? GetRecentBannedVocatives() : std::vector<std::string>();

    std::string sysPrompt = GetStylePrompt(style, rpPrefix, reduceVoc, banned);
    std::string body = R"({"model":")" + EscapeJson(model) +
        R"(","messages":[{"role":"system","content":")" + EscapeJson(sysPrompt) +
        R"("},{"role":"user","content":")" + EscapeJson(input) +
        R"("}],"temperature":0.5,"max_tokens":120})";

    DWORD statusCode = 0, lastErr = 0;
    std::string response;
    PerformGroqHttp(L"POST", L"/openai/v1/chat/completions", apiKey, body, &statusCode, &lastErr, &response);

    if (statusCode != 200) {
        std::string apiErr = ExtractJsonStringAfter(response, 0, "message");
        if (apiErr.empty() && !response.empty()) apiErr = SanitizeOutput(response, 100);
        char errLog[320];
        if (statusCode == 0) {
            snprintf(errLog, sizeof(errLog), "HTTP gagal (winhttp err=%lu) cek koneksi/firewall/TLS.", lastErr);
        } else {
            snprintf(errLog, sizeof(errLog), "Groq HTTP %lu: %s", statusCode, apiErr.empty() ? "unknown error" : apiErr.c_str());
        }
        WriteLog(errLog);
        SetLastStatus(errLog);
        std::string chatErr = "[ATranslate] ";
        chatErr += errLog;
        if (chatErr.size() > 135) chatErr.resize(135);
        EnqueueLocalMsg(0xFFFF5555, chatErr);
        return SanitizeOutput(input, maxLen);
    }

    size_t choicesPos = response.find("\"choices\"");
    size_t msgPos = (choicesPos != std::string::npos) ? response.find("\"message\"", choicesPos) : std::string::npos;
    if (msgPos == std::string::npos) {
        WriteLog("Groq HTTP 200 tapi choices/message tidak ditemukan: " + response.substr(0, 200));
        SetLastStatus("Error: Format JSON Groq tidak sesuai.");
        return SanitizeOutput(input, maxLen);
    }

    std::string translated = SanitizeOutput(ExtractJsonStringAfter(response, msgPos, "content"), maxLen);
    if (isRpCmd) {
        std::string pfxLower = ToLowerSafe(Trim(rpPrefix));
        std::string transLower = ToLowerSafe(translated);
        if (transLower.rfind(pfxLower + " ", 0) == 0) {
            translated = Trim(translated.substr(pfxLower.size() + 1));
        }
    }

    if (translated.empty()) {
        WriteLog("Groq HTTP 200 tapi content kosong.");
        SetLastStatus("Error: Hasil translate kosong.");
        return SanitizeOutput(input, maxLen);
    }

    if (!isRpCmd) {
        RecordRecentOutput(translated);
    }

    if (outSuccess) *outSuccess = true;
    SetLastStatus("OK: " + translated);
    return translated;
}

// ==========================================
// HOOKS: SENDCHAT (THISCALL & CDECL) & SENDCOMMAND
// ==========================================
void HandleChatIntercept(void* thisPtr, bool isCdecl, const char* szText) {
    char safeBuf[256];
    if (!SafeCopyCString(szText, safeBuf, sizeof(safeBuf)) || safeBuf[0] == '\0') {
        if (isCdecl && oSendChatCdecl) SafeCallSendChatCdecl(oSendChatCdecl, szText);
        else if (!isCdecl && oSendChatThis) SafeCallSendChatThis(oSendChatThis, thisPtr, szText);
        return;
    }

    TranslateStyle style = g_CurrentStyle.load();
    if (style != TranslateStyle::OFF && safeBuf[0] != '/') {
        std::string orig(safeBuf);
        WriteLog("[CHAT IN] " + orig);
        std::thread([thisPtr, isCdecl, orig, style]() {
            if (!g_Running.load()) return;
            bool ok = false;
            std::string translated = TranslateText(orig, style, 120, &ok);
            WriteLog(std::string(ok ? "[CHAT OUT OK] " : "[CHAT OUT FALLBACK] ") + translated);
            std::lock_guard<std::mutex> lock(g_QueueMutex);
            g_SendQueue.push({ ActionType::SEND_CHAT, isCdecl ? nullptr : thisPtr, 0, translated });
        }).detach();
        return;
    }

    if (isCdecl && oSendChatCdecl) SafeCallSendChatCdecl(oSendChatCdecl, safeBuf);
    else if (!isCdecl && oSendChatThis) SafeCallSendChatThis(oSendChatThis, thisPtr, safeBuf);
}

void __fastcall Hook_SendChatThis(void* thisPtr, void* edx, const char* szText) {
    HandleChatIntercept(thisPtr, false, szText);
}

void __cdecl Hook_SendChatCdecl(const char* szText) {
    HandleChatIntercept(nullptr, true, szText);
}

void __fastcall Hook_SendCmd(void* thisPtr, void* edx, const char* szCmd) {
    char safeBuf[256];
    if (!SafeCopyCString(szCmd, safeBuf, sizeof(safeBuf))) {
        if (oSendCmd) SafeCallSendCmd(oSendCmd, thisPtr, szCmd);
        return;
    }

    std::string cmdStr(safeBuf);
    std::string trimmed = Trim(cmdStr);
    std::string lowerCmd = ToLowerSafe(trimmed);

    if (lowerCmd == "/tmenu") {
        bool nextState = !g_MenuOpen.load();
        g_MenuOpen.store(nextState);
        WriteLog(nextState ? "/tmenu OPEN" : "/tmenu CLOSE");
        return;
    }

    if (lowerCmd == "/atranslate" || lowerCmd.rfind("/atranslate ", 0) == 0) {
        std::string arg = "";
        if (lowerCmd.size() > 12) arg = Trim(lowerCmd.substr(12));

        if (arg == "off")           SetMode(TranslateStyle::OFF, "/atranslate");
        else if (arg == "gangster") SetMode(TranslateStyle::GANGSTER, "/atranslate");
        else if (arg == "formal")   SetMode(TranslateStyle::FORMAL, "/atranslate");
        else if (arg == "biker")    SetMode(TranslateStyle::BIKER, "/atranslate");
        else if (arg == "faction")  SetMode(TranslateStyle::FACTION, "/atranslate");
        else AddClientMessage(0xFFFFFFFF, "Gunakan: /atranslate [gangster/formal/biker/faction/off]");
        return;
    }

    TranslateStyle style = g_CurrentStyle.load();
    if (style != TranslateStyle::OFF && (lowerCmd.rfind("/me ", 0) == 0 || lowerCmd.rfind("/do ", 0) == 0)) {
        std::string prefix = ToLowerSafe(trimmed.substr(0, 4));
        std::string message = Trim(trimmed.substr(4));
        if (!message.empty()) {
            WriteLog("[CMD IN] " + prefix + message);
            std::thread([prefix, message, style]() {
                if (!g_Running.load()) return;
                bool ok = false;
                std::string translated = TranslateText(message, style, 114, &ok, prefix.c_str());
                WriteLog(std::string(ok ? "[CMD OUT OK] " : "[CMD OUT FALLBACK] ") + prefix + translated);
                std::lock_guard<std::mutex> lock(g_QueueMutex);
                g_SendQueue.push({ ActionType::SEND_CMD, nullptr, 0, prefix + translated });
            }).detach();
            return;
        }
    }

    if (oSendCmd) SafeCallSendCmd(oSendCmd, thisPtr, safeBuf);
}

// ==========================================
// CURSOR HOOKS (FIX KURSOR MACET DI /tmenu)
// ==========================================
BOOL WINAPI Hook_SetCursorPos(int X, int Y) {
    if (g_Running.load() && g_MenuOpen.load()) return TRUE;
    return oSetCursorPos ? oSetCursorPos(X, Y) : FALSE;
}

BOOL WINAPI Hook_ClipCursor(const RECT* lpRect) {
    if (g_Running.load() && g_MenuOpen.load() && lpRect != nullptr) return TRUE;
    return oClipCursor ? oClipCursor(lpRect) : FALSE;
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
            SetCursor(nullptr);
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
        } else if (item.type == ActionType::SEND_CHAT) {
            if (g_SendChatIsCdecl && oSendChatCdecl) {
                SafeCallSendChatCdecl(oSendChatCdecl, item.text.c_str());
            } else if (!g_SendChatIsCdecl && oSendChatThis && IsValidPtr(item.chatThisPtr)) {
                SafeCallSendChatThis(oSendChatThis, item.chatThisPtr, item.text.c_str());
            } else {
                WriteLog("WARNING: FlushSendQueue SEND_CHAT gagal (pointer/hook tidak valid).");
            }
        }
    }
}

void RenderTranslateMenu() {
    std::vector<std::string> modelsCopy;
    std::string statusCopy;
    {
        std::lock_guard<std::mutex> lock(g_ConfigMutex);
        modelsCopy = g_FetchedModels;
        statusCopy = g_LastStatus;
    }

    bool open = true;
    ImGui::SetNextWindowSize(ImVec2(400, 505), ImGuiCond_FirstUseEver);
    if (ImGui::Begin("Auto-Translate v2.3 (/tmenu)", &open, ImGuiWindowFlags_NoCollapse)) {
        TranslateStyle cur = g_CurrentStyle.load();
        ImGui::Text("Mode Aktif : %s", GetStyleName(cur).c_str());
        ImGui::Text("SA-MP      : %s | CODSMP: %s | Addon: %s",
                    g_Offsets.name,
                    g_HasCodSmp ? "ON" : "NO",
                    g_HasSampAddon ? "ON" : "NO");
        ImGui::Separator();

        if (ImGui::Button("OFF", ImVec2(-1, 24)))      SetMode(TranslateStyle::OFF, "menu");
        if (ImGui::Button("Gangster", ImVec2(-1, 24))) SetMode(TranslateStyle::GANGSTER, "menu");
        if (ImGui::Button("Formal", ImVec2(-1, 24)))   SetMode(TranslateStyle::FORMAL, "menu");
        if (ImGui::Button("Biker", ImVec2(-1, 24)))    SetMode(TranslateStyle::BIKER, "menu");
        if (ImGui::Button("Faction", ImVec2(-1, 24)))  SetMode(TranslateStyle::FACTION, "menu");

        bool reduceVoc = g_ReduceVocatives.load();
        if (ImGui::Checkbox("Minimalkan panggilan (anti homie/dawg)", &reduceVoc)) {
            g_ReduceVocatives.store(reduceVoc);
        }

        ImGui::Separator();
        ImGui::Text("Groq API Key:");
        ImGuiInputTextFlags keyFlags = g_ShowKey ? 0 : ImGuiInputTextFlags_Password;
        ImGui::SetNextItemWidth(-1);
        ImGui::InputText("##apikey", g_ApiKeyBuf, sizeof(g_ApiKeyBuf), keyFlags);
        ImGui::Checkbox("Tampilkan key", &g_ShowKey);

        bool fetching = g_FetchingModels.load();
        if (ImGui::Button(fetching ? "Mengambil model..." : "Ambil Daftar Model dari Groq", ImVec2(-1, 24)) && !fetching) {
            std::string keyNow = SanitizeToken(g_ApiKeyBuf);
            if (keyNow.empty()) {
                std::lock_guard<std::mutex> lock(g_ConfigMutex);
                keyNow = g_ApiKey;
            }
            SetLastStatus("Mengambil daftar model aktif dari Groq...");
            FetchGroqModelsAsync(keyNow);
        }

        if (!modelsCopy.empty()) {
            ImGui::Text("Pilih Model Aktif:");
            ImGui::SetNextItemWidth(-1);
            const char* preview = (g_ModelBuf[0] != '\0') ? g_ModelBuf : "-- Pilih Model --";
            if (ImGui::BeginCombo("##modelcombo", preview)) {
                for (size_t i = 0; i < modelsCopy.size(); ++i) {
                    bool selected = (modelsCopy[i] == g_ModelBuf);
                    if (ImGui::Selectable(modelsCopy[i].c_str(), selected)) {
                        strncpy_s(g_ModelBuf, modelsCopy[i].c_str(), sizeof(g_ModelBuf) - 1);
                    }
                    if (selected) ImGui::SetItemDefaultFocus();
                }
                ImGui::EndCombo();
            }
        }

        ImGui::Text("Model Groq (manual / terpilih):");
        ImGui::SetNextItemWidth(-1);
        ImGui::InputText("##model", g_ModelBuf, sizeof(g_ModelBuf));

        if (ImGui::Button("Simpan ke AutoTranslate.ini", ImVec2(-1, 24))) {
            std::string cleanKey   = SanitizeToken(g_ApiKeyBuf);
            std::string cleanModel = SanitizeToken(g_ModelBuf);
            {
                std::lock_guard<std::mutex> lock(g_ConfigMutex);
                g_ApiKey = cleanKey;
                g_Model  = cleanModel;
                strncpy_s(g_ApiKeyBuf, g_ApiKey.c_str(), sizeof(g_ApiKeyBuf) - 1);
                strncpy_s(g_ModelBuf, g_Model.c_str(), sizeof(g_ModelBuf) - 1);
            }
            SaveConfig();
            SetLastStatus("Pengaturan tersimpan ke AutoTranslate.ini");
            AddClientMessage(0xFF00FF00, "[ATranslate] Pengaturan tersimpan ke AutoTranslate.ini");
        }

        if (ImGui::Button("Tes Translate (Groq)", ImVec2(-1, 24))) {
            std::string cleanKey   = SanitizeToken(g_ApiKeyBuf);
            std::string cleanModel = SanitizeToken(g_ModelBuf);
            if (!cleanKey.empty() && !cleanModel.empty()) {
                std::lock_guard<std::mutex> lock(g_ConfigMutex);
                g_ApiKey = cleanKey;
                g_Model  = cleanModel;
            }
            TranslateStyle testStyle = (cur == TranslateStyle::OFF) ? TranslateStyle::GANGSTER : cur;
            SetLastStatus("Menguji koneksi & slang ke Groq...");
            std::thread([testStyle]() {
                if (!g_Running.load()) return;
                bool ok = false;
                std::string res = TranslateText("wkwk santuy bre, gw cabut duluan ya, mager bgt duit lg tipis", testStyle, 114, &ok);
                if (ok) {
                    EnqueueLocalMsg(0xFF00FF00, "[ATranslate TES - " + GetStyleName(testStyle) + "] " + res);
                }
            }).detach();
        }

        ImGui::Separator();
        ImGui::TextWrapped("Status: %s", statusCopy.c_str());
        ImGui::Text("Chat: %s (0x%lX %s) | Cmd: %s",
                    g_SendChatHooked ? "OK" : "OFF",
                    g_HookedSendChatRva,
                    g_SendChatIsCdecl ? "cdecl" : "this",
                    g_SendCmdHooked ? "OK" : "OFF");
        ImGui::Text("Cursor Hook: Set=%s Clip=%s | Pos=(%d,%d)",
                    g_SetCursorPosHooked ? "OK" : "OFF",
                    g_ClipCursorHooked ? "OK" : "OFF",
                    g_LastCursorX, g_LastCursorY);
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
                io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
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
            if (oClipCursor) oClipCursor(nullptr);
            else ClipCursor(nullptr);
            ReleaseCapture();
            SetCursor(nullptr);
            if (g_ImGuiInit.load()) {
                ImGuiIO& io = ImGui::GetIO();
                io.AddMouseButtonEvent(0, false);
                io.AddMouseButtonEvent(1, false);
                io.AddMouseButtonEvent(2, false);
            }
        }
        s_prevMenuOpen = curOpen;

        if (g_ImGuiInit.load() && curOpen && pDevice->TestCooperativeLevel() == D3D_OK) {
            ImGui_ImplDX9_NewFrame();
            ImGui_ImplWin32_NewFrame();

            ImGuiIO& io = ImGui::GetIO();
            if (g_GameHwnd && GetForegroundWindow() == g_GameHwnd) {
                POINT pt;
                if (GetCursorPos(&pt) && ScreenToClient(g_GameHwnd, &pt)) {
                    g_LastCursorX = pt.x;
                    g_LastCursorY = pt.y;
                    io.AddMousePosEvent((float)pt.x, (float)pt.y);
                }
            }
            io.MouseDrawCursor = true;

            ImGui::NewFrame();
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
    { std::ofstream f(g_LogPath, std::ios::trunc); }
    WriteLog("AutoTranslate.asi v2.3 loaded.");

    while (g_Running.load() && (g_SampBase = (DWORD)GetModuleHandleA("samp.dll")) == 0) {
        Sleep(200);
    }
    if (!g_Running.load()) return;

    DWORD sendChatOverride = 0;
    DetectSampVersionAndMods();
    LoadConfig(&sendChatOverride);

    DWORD pNetGame = 0, pInput = 0, pChat = 0;
    while (g_Running.load()) {
        SafeReadDword(g_SampBase + g_Offsets.netGamePtr, &pNetGame);
        SafeReadDword(g_SampBase + g_Offsets.inputPtr,   &pInput);
        SafeReadDword(g_SampBase + g_Offsets.chatPtr,    &pChat);
        if (pNetGame && pInput && pChat) break;
        Sleep(250);
    }
    Sleep(800);
    if (!g_Running.load()) return;

    MH_STATUS mhInit = MH_Initialize();
    if (mhInit != MH_OK && mhInit != MH_ERROR_ALREADY_INITIALIZED) {
        WriteLog("FATAL: MH_Initialize failed.");
        return;
    }

    HMODULE hUser32 = GetModuleHandleA("user32.dll");
    if (hUser32) {
        void* pSetCursorPos = (void*)GetProcAddress(hUser32, "SetCursorPos");
        void* pClipCursor   = (void*)GetProcAddress(hUser32, "ClipCursor");
        if (pSetCursorPos) {
            MH_STATUS s = MH_CreateHook(pSetCursorPos, &Hook_SetCursorPos, reinterpret_cast<LPVOID*>(&oSetCursorPos));
            g_SetCursorPosHooked = (s == MH_OK);
        }
        if (pClipCursor) {
            MH_STATUS s = MH_CreateHook(pClipCursor, &Hook_ClipCursor, reinterpret_cast<LPVOID*>(&oClipCursor));
            g_ClipCursorHooked = (s == MH_OK);
        }
        char curLog[128];
        snprintf(curLog, sizeof(curLog), "Cursor hooks: SetCursorPos=%s ClipCursor=%s",
                 g_SetCursorPosHooked ? "OK" : "OFF", g_ClipCursorHooked ? "OK" : "OFF");
        WriteLog(curLog);
    }

    void* pEndScene = nullptr;
    void* pReset = nullptr;
    if (!GetD3D9Addresses(&pEndScene, &pReset)) {
        WriteLog("Dummy D3D9 failed, fallback ke 0xC97C28...");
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

    DWORD sendCmdAddr = g_SampBase + g_Offsets.sendCmd;
    BYTE bCmd = 0;
    if (SafeReadByte(sendCmdAddr, &bCmd)) {
        MH_STATUS sc = MH_CreateHook((void*)sendCmdAddr, &Hook_SendCmd, reinterpret_cast<LPVOID*>(&oSendCmd));
        g_SendCmdHooked = (sc == MH_OK);
        char logBuf[160];
        snprintf(logBuf, sizeof(logBuf), "SendCmd Hook: addr=0x%lX (RVA=0x%lX) first=0x%02X status=%d",
                 sendCmdAddr, g_Offsets.sendCmd, bCmd, (int)sc);
        WriteLog(logBuf);
    } else {
        WriteLog("ERROR: SendCmd address not executable!");
    }

    DWORD sendChatAddr = ResolveSendChatAddress(sendCmdAddr, sendChatOverride, &g_SendChatIsCdecl);
    g_HookedSendChatRva = sendChatAddr - g_SampBase;
    BYTE bChat = 0;
    if (SafeReadByte(sendChatAddr, &bChat)) {
        MH_STATUS sh = g_SendChatIsCdecl
            ? MH_CreateHook((void*)sendChatAddr, &Hook_SendChatCdecl, reinterpret_cast<LPVOID*>(&oSendChatCdecl))
            : MH_CreateHook((void*)sendChatAddr, &Hook_SendChatThis,  reinterpret_cast<LPVOID*>(&oSendChatThis));
        g_SendChatHooked = (sh == MH_OK);
        char logBuf[160];
        snprintf(logBuf, sizeof(logBuf), "SendChat Hook: addr=0x%lX (RVA=0x%lX) cdecl=%d first=0x%02X status=%d",
                 sendChatAddr, g_HookedSendChatRva, g_SendChatIsCdecl ? 1 : 0, bChat, (int)sh);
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
