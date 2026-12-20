#define NOMINMAX
#include <windows.h>
#include <winhttp.h>
#include <d3d9.h>
#include <cstdint>
#include <string>
#include <sstream>
#include <vector>
#include <map>
#include <thread>
#include <atomic>
#include <mutex>
#include <queue>
#include <condition_variable>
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
// PROVIDER AI, CACHE KAPABILITAS & KONFIGURASI
// ==========================================
enum class ApiProvider {
    GEMINI = 0,
    OPENAI,
    GROQ,
    OPENROUTER,
    MISTRAL,
    CUSTOM
};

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

struct TranslateJob {
    bool isCommand;
    bool isTest;
    bool isCdecl;
    void* chatThisPtr;
    std::string prefix;   // "/me " atau "/do " atau ""
    std::string origText;
    TranslateStyle style;
    size_t maxLen;
};

struct ProviderEndpoint {
    ApiProvider provider;
    std::string name;
    std::string host;
    std::string chatPath;
    std::string modelsPath;
    std::string apiKey;
    std::string model;
    float temperature;
};

struct ModelCaps {
    bool noReasoningEffort = false;
    bool noSystemRole = false;
    bool noTemperature = false;
    bool useMaxCompletionTokens = false;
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
std::atomic<bool> g_FastReasoning(true);
std::atomic<bool> g_EchoResult(false);
std::atomic<bool> g_SendOriginalOnFail(false);
std::atomic<TranslateStyle> g_CurrentStyle(TranslateStyle::OFF);

std::mutex g_QueueMutex;
std::queue<QueuedAction> g_SendQueue;

std::mutex g_JobMutex;
std::condition_variable g_JobCv;
std::queue<TranslateJob> g_JobQueue;

std::mutex g_CapsMutex;
std::map<std::string, ModelCaps> g_ModelCapsCache;

std::mutex g_ConfigMutex;
ApiProvider g_Provider = ApiProvider::GEMINI;
std::string g_ApiKey = "MASUKKAN_API_KEY_ANDA_DISINI";
std::string g_Model  = "";
std::string g_CustomHost = "";
std::string g_CustomChatPath = "/v1/chat/completions";
std::string g_CustomModelsPath = "/v1/models";
float g_Temperature = 0.25f;
std::string g_LastStatus = "Siap. Pilih provider, isi API key, lalu Ambil Daftar Model.";
std::vector<std::string> g_FilteredModels;
std::vector<std::string> g_AllFetchedModels;
std::string g_PendingAutoModel; // diisi worker thread, diaplikasikan UI thread

// Buffer khusus UI (hanya diakses dari thread render / inisialisasi)
int  g_UiProviderIdx = 0;
char g_ApiKeyBuf[256] = { 0 };
char g_ModelBuf[128]  = { 0 };
char g_CustomHostBuf[128] = { 0 };
char g_CustomChatPathBuf[128] = { 0 };
char g_CustomModelsPathBuf[128] = { 0 };
float g_UiTemp = 0.25f;
bool g_ShowKey = false;
bool g_ShowAllModels = false;

std::mutex g_HistoryMutex;
std::vector<std::string> g_RecentOutputs; // 5 output chat terakhir untuk anti-spam panggilan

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
// STRING & PROVIDER HELPERS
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

std::string CollapseSpaces(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    bool prevSpace = false;
    for (char c : s) {
        if (c == ' ') {
            if (!prevSpace) out.push_back(' ');
            prevSpace = true;
        } else {
            out.push_back(c);
            prevSpace = false;
        }
    }
    return Trim(out);
}

std::string SanitizeToken(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (unsigned char c : raw) {
        if (c > ' ' && c < 0x7F && c != '"' && c != '\'') out.push_back((char)c);
    }
    return out;
}

std::string CleanHost(std::string host) {
    host = SanitizeToken(host);
    std::string lower = ToLowerSafe(host);
    if (lower.rfind("https://", 0) == 0) host = host.substr(8);
    else if (lower.rfind("http://", 0) == 0) host = host.substr(7);
    size_t slash = host.find('/');
    if (slash != std::string::npos) host = host.substr(0, slash);
    return host;
}

std::string CleanPath(std::string path, const char* fallback) {
    path = SanitizeToken(path);
    if (path.empty()) return fallback;
    if (path.front() != '/') path.insert(path.begin(), '/');
    return path;
}

std::wstring ToWide(const std::string& utf8) {
    if (utf8.empty()) return L"";
    int len = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), (int)utf8.size(), nullptr, 0);
    if (len <= 0) return std::wstring(utf8.begin(), utf8.end());
    std::wstring out(len, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), (int)utf8.size(), &out[0], len);
    return out;
}

const char* GetProviderName(ApiProvider p) {
    switch (p) {
        case ApiProvider::GEMINI:     return "Gemini";
        case ApiProvider::OPENAI:     return "OpenAI";
        case ApiProvider::GROQ:       return "Groq";
        case ApiProvider::OPENROUTER: return "OpenRouter";
        case ApiProvider::MISTRAL:    return "Mistral";
        case ApiProvider::CUSTOM:     return "Custom";
        default:                      return "Gemini";
    }
}

ApiProvider ParseProviderName(const std::string& raw, const std::string& apiKeyHint) {
    std::string low = ToLowerSafe(Trim(raw));
    if (low == "gemini" || low == "google") return ApiProvider::GEMINI;
    if (low == "openai" || low == "gpt")    return ApiProvider::OPENAI;
    if (low == "groq")                      return ApiProvider::GROQ;
    if (low == "openrouter")                return ApiProvider::OPENROUTER;
    if (low == "mistral")                   return ApiProvider::MISTRAL;
    if (low == "custom")                    return ApiProvider::CUSTOM;

    if (apiKeyHint.rfind("gsk_", 0) == 0)   return ApiProvider::GROQ;
    if (apiKeyHint.rfind("AIza", 0) == 0)   return ApiProvider::GEMINI;
    if (apiKeyHint.rfind("sk-or-", 0) == 0) return ApiProvider::OPENROUTER;
    if (apiKeyHint.rfind("sk-", 0) == 0)    return ApiProvider::OPENAI;
    return ApiProvider::GEMINI;
}

void FillEndpointForProvider(ApiProvider p, const std::string& customHost, const std::string& customChat,
                             const std::string& customModels, ProviderEndpoint* out) {
    out->provider = p;
    out->name = GetProviderName(p);
    switch (p) {
        case ApiProvider::GEMINI:
            out->host = "generativelanguage.googleapis.com";
            out->chatPath = "/v1beta/openai/chat/completions";
            out->modelsPath = "/v1beta/openai/models";
            break;
        case ApiProvider::OPENAI:
            out->host = "api.openai.com";
            out->chatPath = "/v1/chat/completions";
            out->modelsPath = "/v1/models";
            break;
        case ApiProvider::GROQ:
            out->host = "api.groq.com";
            out->chatPath = "/openai/v1/chat/completions";
            out->modelsPath = "/openai/v1/models";
            break;
        case ApiProvider::OPENROUTER:
            out->host = "openrouter.ai";
            out->chatPath = "/api/v1/chat/completions";
            out->modelsPath = "/api/v1/models";
            break;
        case ApiProvider::MISTRAL:
            out->host = "api.mistral.ai";
            out->chatPath = "/v1/chat/completions";
            out->modelsPath = "/v1/models";
            break;
        case ApiProvider::CUSTOM:
            out->host = CleanHost(customHost);
            out->chatPath = CleanPath(customChat, "/v1/chat/completions");
            out->modelsPath = CleanPath(customModels, "/v1/models");
            break;
    }
}

ProviderEndpoint SnapshotConfig() {
    ProviderEndpoint ep;
    std::lock_guard<std::mutex> lock(g_ConfigMutex);
    FillEndpointForProvider(g_Provider, g_CustomHost, g_CustomChatPath, g_CustomModelsPath, &ep);
    ep.apiKey = g_ApiKey;
    ep.model = g_Model;
    ep.temperature = std::clamp(g_Temperature, 0.0f, 1.0f);
    return ep;
}

ModelCaps GetModelCaps(const ProviderEndpoint& ep) {
    std::string key = ep.name + "|" + ep.model;
    std::lock_guard<std::mutex> lock(g_CapsMutex);
    auto it = g_ModelCapsCache.find(key);
    if (it != g_ModelCapsCache.end()) return it->second;
    return ModelCaps{};
}

void SaveModelCaps(const ProviderEndpoint& ep, const ModelCaps& caps) {
    std::string key = ep.name + "|" + ep.model;
    std::lock_guard<std::mutex> lock(g_CapsMutex);
    g_ModelCapsCache[key] = caps;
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
    if (g_RecentOutputs.size() > 5) {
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
    ApiProvider p;
    std::string apiKey, model, cHost, cChat, cModels;
    float temp;
    {
        std::lock_guard<std::mutex> lock(g_ConfigMutex);
        p = g_Provider;
        apiKey = g_ApiKey;
        model  = g_Model;
        cHost = g_CustomHost;
        cChat = g_CustomChatPath;
        cModels = g_CustomModelsPath;
        temp = std::clamp(g_Temperature, 0.0f, 1.0f);
    }

    char tempBuf[16];
    snprintf(tempBuf, sizeof(tempBuf), "%.2f", temp);

    WritePrivateProfileStringA("Config", "Provider", GetProviderName(p), g_IniPath.c_str());
    WritePrivateProfileStringA("Config", "ApiKey", apiKey.c_str(), g_IniPath.c_str());
    WritePrivateProfileStringA("Config", "Model", model.c_str(), g_IniPath.c_str());
    WritePrivateProfileStringA("Config", "Temperature", tempBuf, g_IniPath.c_str());
    WritePrivateProfileStringA("Config", "FastReasoning", g_FastReasoning.load() ? "1" : "0", g_IniPath.c_str());
    WritePrivateProfileStringA("Config", "ReduceVocatives", g_ReduceVocatives.load() ? "1" : "0", g_IniPath.c_str());
    WritePrivateProfileStringA("Config", "EchoResult", g_EchoResult.load() ? "1" : "0", g_IniPath.c_str());
    WritePrivateProfileStringA("Config", "SendOriginalOnFail", g_SendOriginalOnFail.load() ? "1" : "0", g_IniPath.c_str());
    WritePrivateProfileStringA("Config", "CustomHost", cHost.c_str(), g_IniPath.c_str());
    WritePrivateProfileStringA("Config", "CustomChatPath", cChat.c_str(), g_IniPath.c_str());
    WritePrivateProfileStringA("Config", "CustomModelsPath", cModels.c_str(), g_IniPath.c_str());
}

void LoadConfig(DWORD* outSendChatOverride) {
    std::ifstream check(g_IniPath);
    bool exists = check.good();
    check.close();

    if (!exists) {
        WritePrivateProfileStringA("Config", "Provider", "Gemini", g_IniPath.c_str());
        WritePrivateProfileStringA("Config", "ApiKey", g_ApiKey.c_str(), g_IniPath.c_str());
        WritePrivateProfileStringA("Config", "Model", "", g_IniPath.c_str());
        WritePrivateProfileStringA("Config", "Temperature", "0.25", g_IniPath.c_str());
        WritePrivateProfileStringA("Config", "FastReasoning", "1", g_IniPath.c_str());
        WritePrivateProfileStringA("Config", "ReduceVocatives", "1", g_IniPath.c_str());
        WritePrivateProfileStringA("Config", "EchoResult", "0", g_IniPath.c_str());
        WritePrivateProfileStringA("Config", "SendOriginalOnFail", "0", g_IniPath.c_str());
        WritePrivateProfileStringA("Config", "CustomHost", "", g_IniPath.c_str());
        WritePrivateProfileStringA("Config", "CustomChatPath", "/v1/chat/completions", g_IniPath.c_str());
        WritePrivateProfileStringA("Config", "CustomModelsPath", "/v1/models", g_IniPath.c_str());
        WritePrivateProfileStringA("Offsets", "SendChat", "", g_IniPath.c_str());
        WritePrivateProfileStringA("Offsets", "SendCmd", "", g_IniPath.c_str());
        WritePrivateProfileStringA("Offsets", "AddEntry", "", g_IniPath.c_str());
    }

    char provBuf[64] = { 0 };
    char keyBuf[256] = { 0 };
    char modelBuf[128] = { 0 };
    char tempBuf[32] = { 0 };
    char cHostBuf[128] = { 0 };
    char cChatBuf[128] = { 0 };
    char cModelsBuf[128] = { 0 };

    GetPrivateProfileStringA("Config", "Provider", "", provBuf, sizeof(provBuf), g_IniPath.c_str());
    GetPrivateProfileStringA("Config", "ApiKey", g_ApiKey.c_str(), keyBuf, sizeof(keyBuf), g_IniPath.c_str());
    GetPrivateProfileStringA("Config", "Model", "", modelBuf, sizeof(modelBuf), g_IniPath.c_str());
    GetPrivateProfileStringA("Config", "Temperature", "0.25", tempBuf, sizeof(tempBuf), g_IniPath.c_str());
    GetPrivateProfileStringA("Config", "CustomHost", "", cHostBuf, sizeof(cHostBuf), g_IniPath.c_str());
    GetPrivateProfileStringA("Config", "CustomChatPath", "/v1/chat/completions", cChatBuf, sizeof(cChatBuf), g_IniPath.c_str());
    GetPrivateProfileStringA("Config", "CustomModelsPath", "/v1/models", cModelsBuf, sizeof(cModelsBuf), g_IniPath.c_str());

    g_FastReasoning.store(GetPrivateProfileIntA("Config", "FastReasoning", 1, g_IniPath.c_str()) != 0);
    g_ReduceVocatives.store(GetPrivateProfileIntA("Config", "ReduceVocatives", 1, g_IniPath.c_str()) != 0);
    g_EchoResult.store(GetPrivateProfileIntA("Config", "EchoResult", 0, g_IniPath.c_str()) != 0);
    g_SendOriginalOnFail.store(GetPrivateProfileIntA("Config", "SendOriginalOnFail", 0, g_IniPath.c_str()) != 0);

    std::string cleanKey    = SanitizeToken(keyBuf);
    std::string cleanModel  = SanitizeToken(modelBuf);
    std::string cleanHost   = CleanHost(cHostBuf);
    std::string cleanChat   = CleanPath(cChatBuf, "/v1/chat/completions");
    std::string cleanModels = CleanPath(cModelsBuf, "/v1/models");
    ApiProvider parsedProv  = ParseProviderName(provBuf, cleanKey);

    float parsedTemp = 0.25f;
    if (tempBuf[0] != '\0') {
        float val = 0.25f;
        if (sscanf_s(tempBuf, "%f", &val) == 1) {
            parsedTemp = std::clamp(val, 0.0f, 1.0f);
        }
    }

    {
        std::lock_guard<std::mutex> lock(g_ConfigMutex);
        g_Provider = parsedProv;
        g_ApiKey = cleanKey;
        g_Model  = cleanModel;
        g_CustomHost = cleanHost;
        g_CustomChatPath = cleanChat;
        g_CustomModelsPath = cleanModels;
        g_Temperature = parsedTemp;

        g_UiProviderIdx = (int)g_Provider;
        g_UiTemp = g_Temperature;
        strncpy_s(g_ApiKeyBuf, g_ApiKey.c_str(), sizeof(g_ApiKeyBuf) - 1);
        strncpy_s(g_ModelBuf, g_Model.c_str(), sizeof(g_ModelBuf) - 1);
        strncpy_s(g_CustomHostBuf, g_CustomHost.c_str(), sizeof(g_CustomHostBuf) - 1);
        strncpy_s(g_CustomChatPathBuf, g_CustomChatPath.c_str(), sizeof(g_CustomChatPathBuf) - 1);
        strncpy_s(g_CustomModelsPathBuf, g_CustomModelsPath.c_str(), sizeof(g_CustomModelsPathBuf) - 1);
    }

    g_Offsets.sendCmd  = ReadHexOffset("SendCmd",  g_Offsets.sendCmd);
    g_Offsets.addEntry = ReadHexOffset("AddEntry", g_Offsets.addEntry);
    if (outSendChatOverride) {
        *outSendChatOverride = ReadHexOffset("SendChat", 0);
    }
    WriteLog(std::string("Config loaded: Provider=") + GetProviderName(parsedProv) +
             " Model=" + (cleanModel.empty() ? "(empty)" : cleanModel));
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

// Cari & log seluruh target CALL di sekitar CInput::Send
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
    snprintf(fbBuf, sizeof(fbBuf), "Fallback SendChat RVA=0x%lX", g_Offsets.sendChat);
    WriteLog(fbBuf);
    return g_SampBase + g_Offsets.sendChat;
}

// ==========================================
// SA-MP HELPERS & OUTPUT SANITIZER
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

std::string SmartTrimToLimit(std::string s, size_t maxLen) {
    s = StripThinkTags(s);
    s = CollapseSpaces(NormalizeForSamp(s));
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
        s = Trim(s.substr(1, s.size() - 2));
    }
    if (s.size() > maxLen) {
        size_t cut = s.rfind(' ', maxLen);
        if (cut != std::string::npos && cut >= maxLen / 2) {
            s.resize(cut);
        } else {
            s.resize(maxLen);
        }
        while (!s.empty() && (s.back() == ' ' || s.back() == ',' || s.back() == ';' || s.back() == '-' || s.back() == ':')) {
            s.pop_back();
        }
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
// PROMPT: MEANING-LOCK + SLANG-TO-SLANG + ANTI SPAM PANGGILAN
// ==========================================
std::string GetStylePrompt(TranslateStyle style, const char* rpPrefix, bool reduceVocatives,
                           const std::vector<std::string>& recentBanned, size_t maxLen) {
    std::string pfx = rpPrefix ? ToLowerSafe(Trim(rpPrefix)) : "";

    std::string prompt;
    prompt += "You are a precise GTA SA-MP roleplay translator converting Indonesian (including slang, abbreviations, and mixed Indo-English) into natural English matching the assigned persona.\n";
    prompt += "CORE FIDELITY RULES (HIGHEST PRIORITY):\n";
    prompt += "1. Keep the EXACT meaning, intent, subject (I/you/he/she/they/this guy), tense, negation, questions, intensity, and tone of the original message.\n";
    prompt += "2. Do NOT add facts, excuses, reasons, greetings, or commentary that were not in the input. Do NOT drop any clause or detail.\n";
    prompt += "3. Preserve proper nouns, character names, IDs, street/place names, vehicle names, weapons, and exact numbers/$ amounts verbatim.\n";
    prompt += "4. Translate slang MEANING into equivalent-meaning English phrasing/slang for the assigned persona — never translate idioms literally.\n";
    prompt += "5. If the input is already English, keep its exact meaning and adjust only the register/slang cleanly.\n\n";

    prompt += "Indonesian slang & shorthand dictionary:\n";
    prompt += "- Pronouns: gw/gua/gue/ane/w=I/me, lu/lo/elu/ente/u=you, doi=he/she/partner, org/org2=person/people, mrk=they.\n";
    prompt += "- Shortcuts: ga/gak/gk/kagak/nggak/kaga=not, udh/udah/dah=already, blm/belom=not yet, yg=that, dgn/sm=with, dr=from, trs/trus=then, lg=currently/again, skrg=now, bsk=tomorrow, kmrn=yesterday, bgt/bngt/parah=very, aj/aja=just, doang/cma/cuma=only, ntar/tar=later, dpt=get, msh=still, gmn=how, knp=why, dmn=where, kpn=when, emg/emang=really, bkn=not, jgn=don't, krn/karna=because, tp/tapi=but, jd=so/become, bs=can, gbs/gabisa=can't, gtw/gatau=don't know, gpp/gapapa=no problem, mksh/makasih=thanks, mw/mau=want, pny=have, liat=see, tau/tw=know, bikin=make, pake=use/wear, nyari=look for, bntr/bentar=a moment, dl/dulu=first/for now, tlg/tolong=please/help.\n";
    prompt += "- Daily/RP slang: kuy/skuy/gas/gaskeun/hayu=let's go/do it, mager=too lazy/unmotivated, gabut=bored, santuy/santai/selow/kalem=chill/relaxed, cabut/balik/cus=leave/head out, duluan=leave first/ahead, otw=on the way, nongki/nongkrong=hang out, mampir=drop by, kicep/ciut=quiet/intimidated, kepo=nosy, baper=taking it personally, sotoy=know-it-all, songong/tengil/belagu=cocky/arrogant, bacot/ngoceh/nyinyir=talking smack/running your mouth, ribut/gelud=fight/trouble, begal/palak/malak=rob/extort, nyenggol=bump/mess with, cepu/ember=snitch, gacor=running great/performing well, boncos/bokek/kere=broke, tipis=running low/thin, gercep=act fast, ambyar/ancur=messed up/ruined, mantap/gokil=awesome/solid, yoi/sip/siap/aman=alright/all clear/safe, boong/php=lie/false hope, modif=mod/customize, benerin=fix/repair, nabrak=crash into, ngumpet/sembunyi=hide, kabur=run away/flee, capek/pegal=tired, ngantuk=sleepy, laper=hungry, duit/fulus/cuan/receh=money/cash, mbl=car, mtr=motorcycle, tmn=friend, anjir/njir/anjay/buset=damn/whoa (keep same emotion level), wkwk/wk=laugh (haha/heh in casual, omit in formal).\n";
    prompt += "- Particles (nih, tuh, deh, dong, sih, lah, kek, mah, kan, ya): express attitude/emphasis naturally, never translate literally.\n\n";

    switch (style) {
        case TranslateStyle::GANGSTER:
            prompt += "Persona: Grounded Los Santos / South Central West Coast street gangster.\n";
            prompt += "Match slang naturally using realistic contractions and street phrasing (ain't, gonna, tryna, boutta, lowkey, trippin', cocky/outta pocket, dip/bounce, slide, pull up, posted up, whip, bread/cash, beef/static, runnin' your mouth, snitch, hold on, all good). Do NOT force meme clichés into every sentence.\n";
            prompt += "Accurate examples:\n";
            prompt += "\"wkwk santuy bre, gw cabut duluan ya\" -> \"Haha take it easy, I'm boutta dip first.\"\n";
            prompt += "\"gaskeun lah jgn bacot doang\" -> \"Let's slide then, stop just runnin' your mouth.\"\n";
            prompt += "\"songong bgt nih org\" -> \"This guy real cocky, actin' outta pocket.\"\n";
            prompt += "\"mager bgt gw, duit jg lg tipis\" -> \"I'm too lazy to move, and my bread's lookin' thin too.\"\n";
            prompt += "\"jgn cepu lu nanti ribut\" -> \"Don't snitch or it's gonna turn into beef.\"\n";
            prompt += "\"otw nih tunggu bentar\" -> \"Boutta pull up, hold on a sec.\"\n";
            break;

        case TranslateStyle::FORMAL:
            prompt += "Persona: Polite, clear, natural formal English.\n";
            prompt += "Convert Indonesian slang accurately into respectful, standard phrasing with NO slang and NO casual fillers; omit 'wkwk'. Keep it natural and concise (not archaic).\n";
            prompt += "Accurate examples:\n";
            prompt += "\"wkwk santuy bre, gw cabut duluan ya\" -> \"No worries, I will head out first.\"\n";
            prompt += "\"gaskeun lah jgn bacot doang\" -> \"Let's proceed instead of just talking about it.\"\n";
            prompt += "\"songong bgt nih org\" -> \"This person is being very arrogant.\"\n";
            prompt += "\"mager bgt gw, duit jg lg tipis\" -> \"I'm feeling unmotivated to move, and my funds are low too.\"\n";
            prompt += "\"jgn cepu lu nanti ribut\" -> \"Don't report this or it will cause a fight.\"\n";
            prompt += "\"otw nih tunggu bentar\" -> \"I'm on my way now, please wait a moment.\"\n";
            break;

        case TranslateStyle::BIKER:
            prompt += "Persona: Grounded American motorcycle club (MC) biker.\n";
            prompt += "Use gritty road/blue-collar phrasing naturally (ain't, gonna, hell, damn, roll out, hit the road, rollin' in, iron/bike, cage/car, scratch/cash, scrap, flappin' your gums, tore up, posted up, sit tight, take it easy, fair enough). Keep meaning exact; do NOT force 'hell' or 'damn' unless the tone warrants it.\n";
            prompt += "Accurate examples:\n";
            prompt += "\"wkwk santuy bre, gw cabut duluan ya\" -> \"Heh take it easy, I'm rollin' out first.\"\n";
            prompt += "\"gaskeun lah jgn bacot doang\" -> \"Let's roll then, quit just flappin' your gums.\"\n";
            prompt += "\"songong bgt nih org\" -> \"This guy's real cocky.\"\n";
            prompt += "\"motor gw rusak parah nih\" -> \"My iron's tore up real bad.\"\n";
            prompt += "\"mager bgt gw, duit jg lg tipis\" -> \"Too lazy to move right now, and my scratch is runnin' thin too.\"\n";
            prompt += "\"otw nih tunggu bentar\" -> \"Rollin' your way now, hold tight a sec.\"\n";
            break;

        case TranslateStyle::FACTION:
            prompt += "Persona: Disciplined, calm, realistic official English for LEO, EMS, or government faction RP.\n";
            prompt += "Convert slang cleanly into concise professional phrasing (en route, stand by, understood, negative, altercation, disturbance, disrespectful, uncooperative, funds, energy, heading out, proceed). NO street slang and NO 'wkwk'. Keep it natural, not robotic.\n";
            prompt += "Accurate examples:\n";
            prompt += "\"wkwk santuy bre, gw cabut duluan ya\" -> \"No problem, I'm heading out first.\"\n";
            prompt += "\"gaskeun lah jgn bacot doang\" -> \"Let's move out and stop stalling.\"\n";
            prompt += "\"songong bgt nih org\" -> \"This individual is being very disrespectful.\"\n";
            prompt += "\"mager bgt gw, duit jg lg tipis\" -> \"I'm low on energy, and my funds are running low too.\"\n";
            prompt += "\"jgn cepu lu nanti ribut\" -> \"Don't leak this or there will be an altercation.\"\n";
            prompt += "\"otw nih tunggu bentar\" -> \"En route now, please stand by.\"\n";
            break;

        default:
            prompt += "Persona: Natural everyday English preserving exact meaning and casual/neutral level.\n";
            break;
    }

    if (reduceVocatives) {
        prompt += "\nSTRICT VOCATIVE RULE: Do NOT inject or spam nicknames/forms of address such as homie, dawg, fool, ese, cuz, bro, bruh, brother, fam, man, dude, pal, buddy, boss, chief, sir, ma'am, partner, officer, or leading 'Yo,'.\n";
        prompt += "Indonesian casual address words (bre, bro, ngab, cuy, coy, bang, lur, pak, bos) are fillers — drop them unless pointing to a specific third person.\n";
        if (!recentBanned.empty()) {
            prompt += "Banned in this line (recently used): ";
            for (size_t i = 0; i < recentBanned.size(); ++i) {
                if (i > 0) prompt += ", ";
                prompt += recentBanned[i];
            }
            prompt += ".\n";
        }
    }

    if (pfx == "/me") {
        prompt += "\nFormat: GTA RP /me action. Start directly with a lowercase 3rd-person present verb (e.g., 'grabs...', 'checks...', 'pulls...'). Preserve EVERY action/object/target from the input. No first-person 'I', no greetings/vocatives, and DO NOT include '/me' in output.\n";
    } else if (pfx == "/do") {
        prompt += "\nFormat: GTA RP /do scene or condition description. Clear 3rd-person English describing the exact visible state/result from input. No spoken slang fillers or vocatives, and DO NOT include '/do' in output.\n";
    } else {
        prompt += "\nFormat: Direct in-character spoken dialogue.\n";
    }

    prompt += "Output constraint: Maximum " + std::to_string(maxLen) +
              " characters so it is never truncated. Output ONLY the final translated line with no quotes, labels, or explanations.";
    return prompt;
}

// ==========================================
// JSON PARSER & MODEL RANKING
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

size_t SkipJsonWs(const std::string& json, size_t pos, size_t endPos) {
    while (pos < endPos && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' || json[pos] == '\n')) pos++;
    return pos;
}

size_t SkipJsonString(const std::string& json, size_t quotePos) {
    if (quotePos >= json.size() || json[quotePos] != '"') return quotePos;
    bool esc = false;
    for (size_t i = quotePos + 1; i < json.size(); ++i) {
        if (esc) { esc = false; continue; }
        if (json[i] == '\\') { esc = true; continue; }
        if (json[i] == '"') return i + 1;
    }
    return json.size();
}

size_t FindMatchingDelim(const std::string& json, size_t openPos, char openCh, char closeCh) {
    if (openPos >= json.size() || json[openPos] != openCh) return std::string::npos;
    int depth = 0;
    for (size_t i = openPos; i < json.size(); ++i) {
        char c = json[i];
        if (c == '"') {
            i = SkipJsonString(json, i);
            if (i == 0) break;
            --i;
            continue;
        }
        if (c == openCh) depth++;
        else if (c == closeCh) {
            depth--;
            if (depth == 0) return i;
        }
    }
    return std::string::npos;
}

std::string DecodeJsonStringAt(const std::string& json, size_t quotePos, size_t* outNextPos = nullptr) {
    if (quotePos >= json.size() || json[quotePos] != '"') return "";
    std::string out;
    bool escaped = false;
    size_t i = quotePos + 1;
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
            if (outNextPos) *outNextPos = i + 1;
            return out;
        } else {
            out.push_back(c);
        }
    }
    if (outNextPos) *outNextPos = json.size();
    return out;
}

std::string ExtractJsonStringAfter(const std::string& json, size_t startPos, const char* key, size_t* outEndPos = nullptr) {
    std::string pattern = std::string("\"") + key + "\"";
    size_t pos = json.find(pattern, startPos);
    if (pos == std::string::npos) return "";
    pos = json.find(':', pos + pattern.size());
    if (pos == std::string::npos) return "";
    pos = SkipJsonWs(json, pos + 1, json.size());
    if (pos >= json.size() || json[pos] != '"') return "";
    return DecodeJsonStringAt(json, pos, outEndPos);
}

// Cari value posisi milik key di level teratas suatu JSON object { ... }
size_t FindTopLevelKeyValuePos(const std::string& json, size_t objStart, size_t objEnd, const char* targetKey) {
    size_t i = objStart + 1;
    while (i < objEnd) {
        i = SkipJsonWs(json, i, objEnd);
        if (i >= objEnd || json[i] == '}') break;
        if (json[i] == ',') { i++; continue; }
        if (json[i] != '"') { i++; continue; }

        size_t afterKey = 0;
        std::string key = DecodeJsonStringAt(json, i, &afterKey);
        i = SkipJsonWs(json, afterKey, objEnd);
        if (i >= objEnd || json[i] != ':') break;
        i = SkipJsonWs(json, i + 1, objEnd);
        if (i >= objEnd) break;

        if (key == targetKey) return i;

        char ch = json[i];
        if (ch == '"') i = SkipJsonString(json, i);
        else if (ch == '{') {
            size_t end = FindMatchingDelim(json, i, '{', '}');
            i = (end == std::string::npos) ? objEnd : (end + 1);
        } else if (ch == '[') {
            size_t end = FindMatchingDelim(json, i, '[', ']');
            i = (end == std::string::npos) ? objEnd : (end + 1);
        } else {
            while (i < objEnd && json[i] != ',' && json[i] != '}') i++;
        }
    }
    return std::string::npos;
}

std::string ExtractMessageContent(const std::string& json, size_t choicesPos, std::string* outFinishReason) {
    if (outFinishReason) outFinishReason->clear();
    size_t arrPos = json.find('[', choicesPos);
    if (arrPos == std::string::npos) return "";
    size_t firstObj = json.find('{', arrPos);
    if (firstObj == std::string::npos) return "";
    size_t firstObjEnd = FindMatchingDelim(json, firstObj, '{', '}');
    if (firstObjEnd == std::string::npos) return "";

    if (outFinishReason) {
        size_t frPos = FindTopLevelKeyValuePos(json, firstObj, firstObjEnd, "finish_reason");
        if (frPos != std::string::npos && json[frPos] == '"') {
            *outFinishReason = DecodeJsonStringAt(json, frPos, nullptr);
        }
    }

    size_t msgPos = FindTopLevelKeyValuePos(json, firstObj, firstObjEnd, "message");
    if (msgPos == std::string::npos || json[msgPos] != '{') return "";
    size_t msgEnd = FindMatchingDelim(json, msgPos, '{', '}');
    if (msgEnd == std::string::npos) return "";

    size_t contentPos = FindTopLevelKeyValuePos(json, msgPos, msgEnd, "content");
    if (contentPos == std::string::npos) return "";

    if (json[contentPos] == '"') {
        return DecodeJsonStringAt(json, contentPos, nullptr);
    }
    if (json[contentPos] == '[') {
        size_t cArrEnd = FindMatchingDelim(json, contentPos, '[', ']');
        if (cArrEnd == std::string::npos) return "";
        std::string combined;
        size_t p = contentPos + 1;
        while (p < cArrEnd) {
            p = SkipJsonWs(json, p, cArrEnd);
            if (p >= cArrEnd || json[p] == ']') break;
            if (json[p] == ',') { p++; continue; }
            if (json[p] == '{') {
                size_t partEnd = FindMatchingDelim(json, p, '{', '}');
                if (partEnd == std::string::npos) break;
                size_t thoughtPos = FindTopLevelKeyValuePos(json, p, partEnd, "thought");
                bool isThought = (thoughtPos != std::string::npos && json.compare(thoughtPos, 4, "true") == 0);
                if (!isThought) {
                    size_t textPos = FindTopLevelKeyValuePos(json, p, partEnd, "text");
                    if (textPos != std::string::npos && json[textPos] == '"') {
                        std::string t = DecodeJsonStringAt(json, textPos, nullptr);
                        if (!t.empty()) {
                            if (!combined.empty()) combined.push_back(' ');
                            combined += t;
                        }
                    }
                }
                p = partEnd + 1;
            } else {
                p++;
            }
        }
        return combined;
    }
    return "";
}

bool IsHiddenModel(const std::string& id) {
    std::string low = ToLowerSafe(id);
    static const char* kHiddenSubstr[] = {
        "whisper", "tts", "orpheus", "playai", "guard",
        "embedding", "imagen", "veo", "dall-e", "moderation",
        "transcribe", "realtime", "audio", "sora", "aqa",
        "antigravity", "deep-research", "computer-use",
        "-image", "-live", "nano-banana", "lyria", "genie",
        "robotics", "decision", "omni-", "native-audio"
    };
    for (const char* pat : kHiddenSubstr) {
        if (low.find(pat) != std::string::npos) return true;
    }
    if (low == "gemini-2.5-flash") return true;
    return false;
}

int ScoreModelForTranslate(const std::string& id) {
    std::string low = ToLowerSafe(id);
    if (low == "gemini-3.5-flash-lite")         return 1000;
    if (low == "gemini-flash-lite-latest")      return 960;
    if (low == "gemini-3.5-flash")              return 940;
    if (low == "gemini-3.8-flash")              return 920;
    if (low == "gemini-flash-latest")           return 900;
    if (low == "gemini-3.7-flash")              return 880;
    if (low == "gemini-3.6-flash")              return 870;
    if (low == "gemini-4-hydrogen")             return 860;
    if (low == "gemini-helium")                 return 850;
    if (low == "gemini-4-helium")               return 845;
    if (low == "gemma-4-31b-it")                return 830;
    if (low == "gemma-4-26b-a4b-it")            return 820;
    if (low == "llama-3.3-70b-versatile")       return 815;
    if (low == "openai/gpt-oss-120b")           return 805;
    if (low == "gemini-3.1-flash-lite")         return 790;
    if (low == "gemini-3.1-flash-lite-preview") return 780;
    if (low == "gemini-3-flash-preview")        return 760;
    if (low == "gemini-4-carbon")               return 720;
    if (low == "gemini-4-argon")                return 710;
    if (low == "gemini-4-neon")                 return 700;
    if (low == "gemini-3.1-pro-preview")        return 680;
    if (low == "gemini-pro-latest")             return 670;
    if (low == "mistral-small-latest")          return 660;
    if (low == "openrouter/free")               return 650;
    if (low.find("flash-lite") != std::string::npos) return 600;
    if (low.find("flash") != std::string::npos && low.find("2.5") == std::string::npos) return 550;
    if (low.find("gemma-4") != std::string::npos) return 540;
    if (low.find("gpt-") != std::string::npos) return 520;
    if (low.find("llama-3.3") != std::string::npos) return 510;
    if (low.find("qwen") != std::string::npos) return 500;
    if (low.find("gemini-2.5") != std::string::npos) return 50;
    if (IsHiddenModel(id)) return -100;
    return 200;
}

void ParseAndRankModels(const std::string& json, std::vector<std::string>* outFiltered, std::vector<std::string>* outAll) {
    outFiltered->clear();
    outAll->clear();

    size_t searchPos = json.find("\"data\"");
    if (searchPos == std::string::npos) searchPos = 0;

    while (searchPos < json.size()) {
        size_t nextPos = 0;
        std::string id = SanitizeToken(ExtractJsonStringAfter(json, searchPos, "id", &nextPos));
        if (nextPos == 0 || id.empty()) break;
        searchPos = nextPos;

        if (id.rfind("models/", 0) == 0) {
            id = id.substr(7);
        }

        std::string lower = ToLowerSafe(id);
        if (lower == "list" || lower == "model") continue;
        if (std::find(outAll->begin(), outAll->end(), id) != outAll->end()) continue;

        outAll->push_back(id);
        if (!IsHiddenModel(id)) {
            outFiltered->push_back(id);
        }
    }

    auto cmp = [](const std::string& a, const std::string& b) {
        int sa = ScoreModelForTranslate(a);
        int sb = ScoreModelForTranslate(b);
        if (sa != sb) return sa > sb;
        return a < b;
    };
    std::sort(outFiltered->begin(), outFiltered->end(), cmp);
    std::sort(outAll->begin(), outAll->end(), cmp);
}

// ==========================================
// HTTP CLIENT (WINHTTP + TLS 1.2/1.3 + TIMEOUT 30s)
// ==========================================
bool PerformApiHttp(const ProviderEndpoint& ep, const wchar_t* method, const std::string& path,
                    const std::string& body, DWORD* outStatus, DWORD* outErr, std::string* outResponse) {
    *outStatus = 0;
    *outErr = 0;
    outResponse->clear();

    if (ep.host.empty()) {
        *outErr = ERROR_INVALID_PARAMETER;
        return false;
    }

    HINTERNET hSession = WinHttpOpen(L"Mozilla/5.0 SAMPAutoTranslate/2.5",
                                     WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                     WINHTTP_NO_PROXY_NAME,
                                     WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) { *outErr = GetLastError(); return false; }

    DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
    if (!WinHttpSetOption(hSession, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols))) {
        protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
        WinHttpSetOption(hSession, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols));
    }
    // Resolve 8s, Connect 8s, Send 10s, Receive 30s (menghindari err=12002)
    WinHttpSetTimeouts(hSession, 8000, 8000, 10000, 30000);

    std::wstring wHost = ToWide(ep.host);
    HINTERNET hConnect = WinHttpConnect(hSession, wHost.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!hConnect) { *outErr = GetLastError(); WinHttpCloseHandle(hSession); return false; }

    std::wstring wPath = ToWide(path);
    HINTERNET hRequest = WinHttpOpenRequest(hConnect, method, wPath.c_str(), nullptr, WINHTTP_NO_REFERER,
                                            WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!hRequest) {
        *outErr = GetLastError();
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return false;
    }

    std::wstring wKey = ToWide(ep.apiKey);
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

void FetchModelsAsync(ProviderEndpoint ep) {
    if (g_FetchingModels.exchange(true)) return;

    std::thread([ep]() {
        struct Guard {
            ~Guard() { g_FetchingModels.store(false); }
        } guard;

        if (!g_Running.load()) return;
        if (ep.apiKey.empty() || ep.apiKey.find("MASUKKAN_API_KEY") != std::string::npos) {
            SetLastStatus("Error: Isi API Key dulu sebelum mengambil daftar model.");
            EnqueueLocalMsg(0xFFFFAA00, "[ATranslate] Isi API Key dulu sebelum ambil model.");
            return;
        }
        if (ep.host.empty()) {
            SetLastStatus("Error: Host API kosong (cek pengaturan Custom).");
            return;
        }

        DWORD statusCode = 0, lastErr = 0;
        std::string response;
        PerformApiHttp(ep, L"GET", ep.modelsPath, "", &statusCode, &lastErr, &response);

        if (statusCode != 200) {
            std::string apiErr = ExtractJsonStringAfter(response, 0, "message");
            char errLog[320];
            if (statusCode == 0) {
                snprintf(errLog, sizeof(errLog), "%s /models gagal (winhttp err=%lu).", ep.name.c_str(), lastErr);
            } else {
                snprintf(errLog, sizeof(errLog), "%s /models HTTP %lu: %s", ep.name.c_str(), statusCode,
                         apiErr.empty() ? "unknown" : apiErr.c_str());
            }
            WriteLog(errLog);
            SetLastStatus(errLog);
            EnqueueLocalMsg(0xFFFF5555, std::string("[ATranslate] ") + errLog);
            return;
        }

        std::vector<std::string> filtered, all;
        ParseAndRankModels(response, &filtered, &all);
        if (all.empty()) {
            WriteLog(ep.name + " /models HTTP 200 tetapi daftar model kosong.");
            SetLastStatus("Tidak ada model ditemukan untuk API key ini.");
            EnqueueLocalMsg(0xFFFFAA00, "[ATranslate] Daftar model kosong untuk API key ini.");
            return;
        }

        std::string autoPick;
        bool currentValid = !ep.model.empty() &&
                            (std::find(filtered.begin(), filtered.end(), ep.model) != filtered.end());
        if (!currentValid) {
            autoPick = !filtered.empty() ? filtered[0] : all[0];
        }

        std::string logPreview;
        size_t logCount = std::min<size_t>(filtered.empty() ? all.size() : filtered.size(), 12);
        const auto& src = filtered.empty() ? all : filtered;
        for (size_t i = 0; i < logCount; ++i) {
            if (i > 0) logPreview += ", ";
            logPreview += src[i];
        }
        WriteLog(ep.name + " models: total=" + std::to_string(all.size()) +
                 " chat=" + std::to_string(filtered.size()) +
                 " top=[" + logPreview + "]" +
                 (autoPick.empty() ? "" : (" autoPick=" + autoPick)));

        {
            std::lock_guard<std::mutex> lock(g_ConfigMutex);
            g_FilteredModels = filtered;
            g_AllFetchedModels = all;
            if (!autoPick.empty()) {
                g_PendingAutoModel = autoPick;
                g_Model = autoPick;
                g_LastStatus = ep.name + ": " + std::to_string(filtered.size()) + " model chat siap! Auto-pilih: " + autoPick + " (klik Simpan).";
            } else {
                g_LastStatus = ep.name + ": " + std::to_string(filtered.size()) + " model chat siap! Pilih lalu klik Simpan.";
            }
        }
        std::string msg = "[ATranslate] " + ep.name + ": " + std::to_string(filtered.size()) + " model chat siap.";
        if (!autoPick.empty()) msg += " Auto-pilih: " + autoPick;
        EnqueueLocalMsg(0xFF00FF00, msg);
    }).detach();
}

std::string BuildChatJsonBody(const ProviderEndpoint& ep, const std::string& sysPrompt, const std::string& input,
                              const ModelCaps& caps, int maxTokens, bool sendReasoningLow) {
    std::string body = R"({"model":")" + EscapeJson(ep.model) + R"(","messages":[)";
    if (!caps.noSystemRole) {
        body += R"({"role":"system","content":")" + EscapeJson(sysPrompt) + R"("},{"role":"user","content":")" + EscapeJson(input) + R"("})";
    } else {
        std::string merged = sysPrompt + "\n\nInput:\n" + input;
        body += R"({"role":"user","content":")" + EscapeJson(merged) + R"("})";
    }
    body += "]";

    if (!caps.noTemperature) {
        char tempBuf[16];
        snprintf(tempBuf, sizeof(tempBuf), "%.2f", std::clamp(ep.temperature, 0.0f, 1.0f));
        body += R"(,"temperature":)";
        body += tempBuf;
    }

    if (caps.useMaxCompletionTokens) {
        body += R"(,"max_completion_tokens":)" + std::to_string(maxTokens);
    } else {
        body += R"(,"max_tokens":)" + std::to_string(maxTokens);
    }

    bool allowReasoningField = (ep.provider == ApiProvider::GEMINI ||
                                ep.provider == ApiProvider::OPENAI ||
                                ep.provider == ApiProvider::GROQ ||
                                ep.provider == ApiProvider::OPENROUTER);
    if (sendReasoningLow && allowReasoningField && !caps.noReasoningEffort) {
        body += R"(,"reasoning_effort":"low")";
    }

    body += "}";
    return body;
}

std::string TranslateWithEndpoint(const ProviderEndpoint& ep, const std::string& input, TranslateStyle style,
                                  size_t maxLen, bool* outSuccess, const char* rpPrefix = "") {
    if (outSuccess) *outSuccess = false;
    if (style == TranslateStyle::OFF || input.empty()) return input;

    if (ep.apiKey.empty() || ep.apiKey.find("MASUKKAN_API_KEY") != std::string::npos) {
        SetLastStatus("Error: API Key belum diisi.");
        EnqueueLocalMsg(0xFFFFAA00, "[ATranslate] API Key " + ep.name + " belum diisi! Atur di /tmenu lalu klik Simpan.");
        return "";
    }
    if (ep.model.empty()) {
        SetLastStatus("Error: Model belum dipilih. Klik 'Ambil Daftar Model'.");
        EnqueueLocalMsg(0xFFFFAA00, "[ATranslate] Model belum dipilih! Klik Ambil Daftar Model di /tmenu.");
        return "";
    }
    if (ep.host.empty()) {
        SetLastStatus("Error: Custom Host kosong.");
        return "";
    }

    bool reduceVoc = g_ReduceVocatives.load();
    bool isRpCmd = (rpPrefix && rpPrefix[0] != '\0');
    std::vector<std::string> banned = (reduceVoc && !isRpCmd) ? GetRecentBannedVocatives() : std::vector<std::string>();
    std::string sysPrompt = GetStylePrompt(style, rpPrefix, reduceVoc, banned, maxLen);

    ModelCaps caps = GetModelCaps(ep);
    bool capsChanged = false;
    bool useReasoningLow = g_FastReasoning.load();
    int maxTokens = 2048;

    DWORD statusCode = 0, lastErr = 0;
    std::string response;
    std::string rawContent;
    std::string finishReason;

    for (int attempt = 0; attempt < 5; ++attempt) {
        std::string body = BuildChatJsonBody(ep, sysPrompt, input, caps, maxTokens, useReasoningLow);
        PerformApiHttp(ep, L"POST", ep.chatPath, body, &statusCode, &lastErr, &response);

        if (statusCode == 400) {
            std::string apiErr = ExtractJsonStringAfter(response, 0, "message");
            std::string errLow = ToLowerSafe(apiErr + " " + response.substr(0, 300));
            bool retried = false;

            if (!caps.noReasoningEffort && useReasoningLow && errLow.find("reasoning") != std::string::npos) {
                caps.noReasoningEffort = true;
                capsChanged = true;
                retried = true;
                WriteLog("[" + ep.name + " | " + ep.model + "] Auto-retry: disable reasoning_effort");
            } else if (!caps.noSystemRole && (errLow.find("developer instruction") != std::string::npos || errLow.find("system role") != std::string::npos)) {
                caps.noSystemRole = true;
                capsChanged = true;
                retried = true;
                WriteLog("[" + ep.name + " | " + ep.model + "] Auto-retry: merge system prompt ke user");
            } else if (!caps.useMaxCompletionTokens && errLow.find("max_completion_tokens") != std::string::npos) {
                caps.useMaxCompletionTokens = true;
                capsChanged = true;
                retried = true;
                WriteLog("[" + ep.name + " | " + ep.model + "] Auto-retry: pakai max_completion_tokens");
            } else if (!caps.noTemperature && errLow.find("temperature") != std::string::npos) {
                caps.noTemperature = true;
                capsChanged = true;
                retried = true;
                WriteLog("[" + ep.name + " | " + ep.model + "] Auto-retry: hapus parameter temperature");
            }
            if (retried) continue;
            break;
        }

        if (statusCode == 200) {
            size_t choicesPos = response.find("\"choices\"");
            if (choicesPos == std::string::npos) break;
            rawContent = ExtractMessageContent(response, choicesPos, &finishReason);
            if (rawContent.empty() && finishReason == "length" && maxTokens < 4096) {
                maxTokens = 4096;
                WriteLog("[" + ep.name + " | " + ep.model + "] content kosong (finish_reason=length), retry max_tokens=4096");
                continue;
            }
            break;
        }
        break;
    }

    if (capsChanged) {
        SaveModelCaps(ep, caps);
    }

    if (statusCode != 200) {
        std::string apiErr = ExtractJsonStringAfter(response, 0, "message");
        if (apiErr.empty() && !response.empty()) apiErr = SmartTrimToLimit(response, 100);
        char errLog[384];
        if (statusCode == 0) {
            snprintf(errLog, sizeof(errLog), "%s | %s HTTP gagal (winhttp err=%lu) cek koneksi/firewall/TLS.",
                     ep.name.c_str(), ep.model.c_str(), lastErr);
        } else {
            snprintf(errLog, sizeof(errLog), "%s | %s HTTP %lu: %s",
                     ep.name.c_str(), ep.model.c_str(), statusCode,
                     apiErr.empty() ? "unknown error" : apiErr.c_str());
        }
        WriteLog(errLog);
        SetLastStatus(errLog);
        std::string chatErr = std::string("[ATranslate] ") + errLog;
        if (chatErr.size() > 135) chatErr.resize(135);
        EnqueueLocalMsg(0xFFFF5555, chatErr);
        return "";
    }

    size_t choicesPos = response.find("\"choices\"");
    if (choicesPos == std::string::npos) {
        WriteLog("[" + ep.name + " | " + ep.model + "] HTTP 200 tanpa choices: " + SmartTrimToLimit(response, 260));
        SetLastStatus("Error: Format JSON API tidak sesuai.");
        return "";
    }

    std::string translated = SmartTrimToLimit(rawContent, maxLen);
    if (isRpCmd) {
        std::string pfxLower = ToLowerSafe(Trim(rpPrefix));
        std::string transLower = ToLowerSafe(translated);
        if (transLower.rfind(pfxLower + " ", 0) == 0) {
            translated = Trim(translated.substr(pfxLower.size() + 1));
        }
    }

    if (translated.empty()) {
        std::string snippet = SmartTrimToLimit(response, 280);
        std::string logMsg = "[" + ep.name + " | " + ep.model + "] HTTP 200 content kosong" +
                             (finishReason.empty() ? "" : (" (finish_reason=" + finishReason + ")")) +
                             " raw=" + snippet;
        WriteLog(logMsg);
        SetLastStatus("Content kosong (" + ep.model + "). Coba gemini-3.5-flash-lite atau cek log.");
        EnqueueLocalMsg(0xFFFFAA00, "[ATranslate] Content kosong dari " + ep.model + " (cek AutoTranslate.log).");
        return "";
    }

    if (outSuccess) *outSuccess = true;
    SetLastStatus("OK (" + ep.model + "): " + translated);
    return translated;
}

// ==========================================
// SEQUENTIAL WORKER QUEUE (URUT & KONSISTEN)
// ==========================================
void EnqueueTranslateJob(TranslateJob job) {
    {
        std::lock_guard<std::mutex> lock(g_JobMutex);
        g_JobQueue.push(std::move(job));
    }
    g_JobCv.notify_one();
}

void TranslateWorkerLoop() {
    while (g_Running.load()) {
        TranslateJob job;
        {
            std::unique_lock<std::mutex> lock(g_JobMutex);
            g_JobCv.wait(lock, []() { return !g_JobQueue.empty() || !g_Running.load(); });
            if (!g_Running.load()) break;
            job = std::move(g_JobQueue.front());
            g_JobQueue.pop();
        }

        ProviderEndpoint ep = SnapshotConfig();
        bool ok = false;
        std::string translated = TranslateWithEndpoint(ep, job.origText, job.style, job.maxLen, &ok, job.prefix.c_str());

        if (job.isTest) {
            if (ok) {
                WriteLog("[TEST OK | " + ep.name + " | " + ep.model + "] " + job.origText + " -> " + translated);
                EnqueueLocalMsg(0xFF00FF00, "[TES " + GetStyleName(job.style) + "] " + translated);
            }
            continue;
        }

        if (ok) {
            if (!job.isCommand) RecordRecentOutput(translated);
            std::string finalOut = job.prefix + translated;
            WriteLog(std::string(job.isCommand ? "[CMD OUT SENT] " : "[CHAT OUT SENT] ") + finalOut);
            {
                std::lock_guard<std::mutex> lock(g_QueueMutex);
                g_SendQueue.push({ job.isCommand ? ActionType::SEND_CMD : ActionType::SEND_CHAT,
                                   job.isCdecl ? nullptr : job.chatThisPtr, 0, finalOut });
            }
            if (g_EchoResult.load()) {
                EnqueueLocalMsg(0xFFBBDDFF, "[ATranslate ->] " + finalOut);
            }
        } else {
            if (g_SendOriginalOnFail.load()) {
                std::string fallbackOut = job.prefix + SmartTrimToLimit(job.origText, job.maxLen);
                WriteLog("[FAIL FALLBACK SENT] " + fallbackOut);
                std::lock_guard<std::mutex> lock(g_QueueMutex);
                g_SendQueue.push({ job.isCommand ? ActionType::SEND_CMD : ActionType::SEND_CHAT,
                                   job.isCdecl ? nullptr : job.chatThisPtr, 0, fallbackOut });
            } else {
                WriteLog("[FAIL BLOCKED] Pesan ditahan agar teks asli tidak bocor.");
                EnqueueLocalMsg(0xFFFF8800, "[ATranslate] Translate gagal — pesan ditahan (cek Status di /tmenu).");
            }
        }
    }
}

// ==========================================
// HOOKS: SENDCHAT & SENDCOMMAND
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
        EnqueueTranslateJob({ false, false, isCdecl, thisPtr, "", orig, style, 124 });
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
            EnqueueTranslateJob({ true, false, false, nullptr, prefix, message, style, 118 });
            return;
        }
    }

    if (oSendCmd) SafeCallSendCmd(oSendCmd, thisPtr, safeBuf);
}

// ==========================================
// CURSOR & WNDPROC HOOKS
// ==========================================
BOOL WINAPI Hook_SetCursorPos(int X, int Y) {
    if (g_Running.load() && g_MenuOpen.load()) return TRUE;
    return oSetCursorPos ? oSetCursorPos(X, Y) : FALSE;
}

BOOL WINAPI Hook_ClipCursor(const RECT* lpRect) {
    if (g_Running.load() && g_MenuOpen.load() && lpRect != nullptr) return TRUE;
    return oClipCursor ? oClipCursor(lpRect) : FALSE;
}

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

void ApplyUiConfigToRuntime() {
    std::lock_guard<std::mutex> lock(g_ConfigMutex);
    g_Provider = (ApiProvider)std::clamp(g_UiProviderIdx, 0, 5);
    g_ApiKey = SanitizeToken(g_ApiKeyBuf);
    g_Model  = SanitizeToken(g_ModelBuf);
    g_CustomHost = CleanHost(g_CustomHostBuf);
    g_CustomChatPath = CleanPath(g_CustomChatPathBuf, "/v1/chat/completions");
    g_CustomModelsPath = CleanPath(g_CustomModelsPathBuf, "/v1/models");
    g_Temperature = std::clamp(g_UiTemp, 0.0f, 1.0f);

    strncpy_s(g_ApiKeyBuf, g_ApiKey.c_str(), sizeof(g_ApiKeyBuf) - 1);
    strncpy_s(g_ModelBuf, g_Model.c_str(), sizeof(g_ModelBuf) - 1);
    strncpy_s(g_CustomHostBuf, g_CustomHost.c_str(), sizeof(g_CustomHostBuf) - 1);
    strncpy_s(g_CustomChatPathBuf, g_CustomChatPath.c_str(), sizeof(g_CustomChatPathBuf) - 1);
    strncpy_s(g_CustomModelsPathBuf, g_CustomModelsPath.c_str(), sizeof(g_CustomModelsPathBuf) - 1);
}

void RenderTranslateMenu() {
    std::vector<std::string> modelsCopy;
    std::string statusCopy;
    std::string autoPick;
    {
        std::lock_guard<std::mutex> lock(g_ConfigMutex);
        if (!g_PendingAutoModel.empty()) {
            autoPick = g_PendingAutoModel;
            g_PendingAutoModel.clear();
        }
        modelsCopy = g_ShowAllModels ? g_AllFetchedModels : g_FilteredModels;
        if (modelsCopy.empty() && !g_AllFetchedModels.empty()) modelsCopy = g_AllFetchedModels;
        statusCopy = g_LastStatus;
    }

    if (!autoPick.empty()) {
        strncpy_s(g_ModelBuf, autoPick.c_str(), sizeof(g_ModelBuf) - 1);
    }

    static const char* kProviderItems[] = {
        "Gemini (OpenAI-compat)", "OpenAI", "Groq", "OpenRouter", "Mistral", "Custom"
    };

    bool open = true;
    ImGui::SetNextWindowSize(ImVec2(440, 645), ImGuiCond_FirstUseEver);
    if (ImGui::Begin("Auto-Translate v2.5 (/tmenu)", &open, ImGuiWindowFlags_NoCollapse)) {
        TranslateStyle cur = g_CurrentStyle.load();
        ImGui::Text("Mode Aktif : %s", GetStyleName(cur).c_str());
        ImGui::Text("SA-MP      : %s | CODSMP: %s | Addon: %s",
                    g_Offsets.name,
                    g_HasCodSmp ? "ON" : "NO",
                    g_HasSampAddon ? "ON" : "NO");
        ImGui::Separator();

        if (ImGui::Button("OFF", ImVec2(-1, 22)))      SetMode(TranslateStyle::OFF, "menu");
        if (ImGui::Button("Gangster", ImVec2(-1, 22))) SetMode(TranslateStyle::GANGSTER, "menu");
        if (ImGui::Button("Formal", ImVec2(-1, 22)))   SetMode(TranslateStyle::FORMAL, "menu");
        if (ImGui::Button("Biker", ImVec2(-1, 22)))    SetMode(TranslateStyle::BIKER, "menu");
        if (ImGui::Button("Faction", ImVec2(-1, 22)))  SetMode(TranslateStyle::FACTION, "menu");

        bool reduceVoc = g_ReduceVocatives.load();
        if (ImGui::Checkbox("Minimalkan panggilan (anti homie/dawg)", &reduceVoc)) {
            g_ReduceVocatives.store(reduceVoc);
        }
        bool fastReason = g_FastReasoning.load();
        if (ImGui::Checkbox("Batasi thinking (reasoning_effort: low)", &fastReason)) {
            g_FastReasoning.store(fastReason);
        }
        bool echoRes = g_EchoResult.load();
        if (ImGui::Checkbox("Echo hasil lokal di chat", &echoRes)) {
            g_EchoResult.store(echoRes);
        }
        bool sendOrig = g_SendOriginalOnFail.load();
        if (ImGui::Checkbox("Kirim teks asli jika API gagal", &sendOrig)) {
            g_SendOriginalOnFail.store(sendOrig);
        }

        ImGui::Separator();
        ImGui::Text("Provider AI:");
        ImGui::SetNextItemWidth(-1);
        if (ImGui::Combo("##provider", &g_UiProviderIdx, kProviderItems, 6)) {
            // Reset model agar tidak membawa sisa model provider sebelumnya
            g_ModelBuf[0] = '\0';
            std::lock_guard<std::mutex> lock(g_ConfigMutex);
            g_Provider = (ApiProvider)std::clamp(g_UiProviderIdx, 0, 5);
            g_Model.clear();
            g_PendingAutoModel.clear();
            g_FilteredModels.clear();
            g_AllFetchedModels.clear();
            g_LastStatus = std::string("Provider -> ") + GetProviderName(g_Provider) +
                           ". Isi API Key lalu klik Ambil Daftar Model.";
        }

        if (g_UiProviderIdx == (int)ApiProvider::CUSTOM) {
            ImGui::Text("Custom Host (tanpa https://):");
            ImGui::SetNextItemWidth(-1);
            ImGui::InputText("##chost", g_CustomHostBuf, sizeof(g_CustomHostBuf));
            ImGui::Text("Chat Path:");
            ImGui::SetNextItemWidth(-1);
            ImGui::InputText("##cchat", g_CustomChatPathBuf, sizeof(g_CustomChatPathBuf));
            ImGui::Text("Models Path:");
            ImGui::SetNextItemWidth(-1);
            ImGui::InputText("##cmodels", g_CustomModelsPathBuf, sizeof(g_CustomModelsPathBuf));
        }

        ImGui::Text("API Key (%s):", GetProviderName((ApiProvider)g_UiProviderIdx));
        ImGuiInputTextFlags keyFlags = g_ShowKey ? 0 : ImGuiInputTextFlags_Password;
        ImGui::SetNextItemWidth(-1);
        ImGui::InputText("##apikey", g_ApiKeyBuf, sizeof(g_ApiKeyBuf), keyFlags);
        ImGui::Checkbox("Tampilkan key", &g_ShowKey);

        ImGui::Text("Temperature (rendah = makna lebih setia):");
        ImGui::SetNextItemWidth(-1);
        ImGui::SliderFloat("##temp", &g_UiTemp, 0.0f, 1.0f, "%.2f");

        bool fetching = g_FetchingModels.load();
        if (ImGui::Button(fetching ? "Mengambil model..." : "Ambil Daftar Model", ImVec2(-1, 24)) && !fetching) {
            ApplyUiConfigToRuntime();
            ProviderEndpoint ep = SnapshotConfig();
            SetLastStatus("Mengambil daftar model aktif dari " + ep.name + "...");
            FetchModelsAsync(ep);
        }

        if (!modelsCopy.empty()) {
            ImGui::Text("Pilih Model Chat (urutan = rekomendasi):");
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
            ImGui::Checkbox("Tampilkan semua model (termasuk non-chat/lama)", &g_ShowAllModels);
        }

        ImGui::Text("Model (manual / terpilih):");
        ImGui::SetNextItemWidth(-1);
        ImGui::InputText("##model", g_ModelBuf, sizeof(g_ModelBuf));

        if (ImGui::Button("Simpan ke AutoTranslate.ini", ImVec2(-1, 24))) {
            ApplyUiConfigToRuntime();
            SaveConfig();
            SetLastStatus("Pengaturan tersimpan ke AutoTranslate.ini");
            AddClientMessage(0xFF00FF00, "[ATranslate] Pengaturan tersimpan ke AutoTranslate.ini");
        }

        if (ImGui::Button("Tes Translate (Slang)", ImVec2(-1, 24))) {
            ApplyUiConfigToRuntime();
            TranslateStyle testStyle = (cur == TranslateStyle::OFF) ? TranslateStyle::GANGSTER : cur;
            SetLastStatus("Menguji translate slang...");
            EnqueueTranslateJob({ false, true, false, nullptr, "",
                                  "wkwk santuy bre, gw cabut duluan ya, mager bgt duit jg lg tipis",
                                  testStyle, 124 });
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
    WriteLog("AutoTranslate.asi v2.5 loaded.");

    while (g_Running.load() && (g_SampBase = (DWORD)GetModuleHandleA("samp.dll")) == 0) {
        Sleep(200);
    }
    if (!g_Running.load()) return;

    DWORD sendChatOverride = 0;
    DetectSampVersionAndMods();
    LoadConfig(&sendChatOverride);

    std::thread(TranslateWorkerLoop).detach();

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
        g_JobCv.notify_all();
        if (g_GameHwnd && IsWindow(g_GameHwnd) && oWndProc) {
            if (g_IsUnicodeWnd) SetWindowLongPtrW(g_GameHwnd, GWLP_WNDPROC, (LONG_PTR)oWndProc);
            else SetWindowLongPtrA(g_GameHwnd, GWLP_WNDPROC, (LONG_PTR)oWndProc);
        }
        MH_DisableHook(MH_ALL_HOOKS);
        MH_Uninitialize();
    }
    return TRUE;
}
