// VON Translator ASI Edition (Ported 1:1 from VON.lua)
// Target: GTA SA-MP 0.3.DL-R1 (32-bit x86 / MSVC C++17)
// Commands: /t, /vonkey, /vonlevel, /vonstyle, /vontarget, /vonmodel, /vonhelp

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <winhttp.h>
#include <cstdio>
#include <string>
#include <vector>
#include <unordered_map>
#include <fstream>
#include <sstream>
#include <thread>
#include <atomic>
#include <mutex>
#include <algorithm>
#include <cmath>
#include <cctype>

#pragma comment(lib, "winhttp.lib")

// ============================================================
// Konfigurasi & Offset SA-MP 0.3.DL-R1
// ============================================================
namespace Samp03DL {
    constexpr uintptr_t SAMP_INFO_OFFSET          = 0x2ACA24;
    constexpr uintptr_t SAMP_CHAT_INFO_OFFSET     = 0x2ACA10;
    constexpr uintptr_t SAMP_INPUT_INFO_OFFSET    = 0x2ACA14;

    // CChat::AddEntry(void* this, int type, const char* text, const char* prefix, D3DCOLOR textColor, D3DCOLOR prefixColor)
    constexpr uintptr_t FUNC_CHAT_ADD_ENTRY       = 0x67460;
    constexpr uintptr_t FUNC_ADD_CLIENT_COMMAND   = 0x691B0;  // CInput::AddCommand(void* this, const char*, CMDPROC)
    constexpr uintptr_t FUNC_SEND_CHAT            = 0x5820;   // CLocalPlayer::Say(void* this, const char*)

    using CmdProc_t = void(__cdecl*)(const char* params);
    using AddEntry_t = void(__thiscall*)(void* chatPtr, int type, const char* text, const char* prefix, DWORD textColor, DWORD prefixColor);
    using AddClientCommand_t = void(__thiscall*)(void* inputPtr, const char* cmd, CmdProc_t func);
    using SendChat_t = void(__thiscall*)(void* localPlayerPtr, const char* text);

    static bool SafeCallAddEntry(uintptr_t fnAddr, void* chatPtr, int type, const char* text, const char* prefix, DWORD textColor, DWORD prefixColor) {
        auto fn = reinterpret_cast<AddEntry_t>(fnAddr);
        __try {
            fn(chatPtr, type, text, prefix, textColor, prefixColor);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static bool SafeCallAddCommand(uintptr_t fnAddr, void* inputPtr, const char* cmd, CmdProc_t func) {
        auto fn = reinterpret_cast<AddClientCommand_t>(fnAddr);
        __try {
            fn(inputPtr, cmd, func);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static bool SafeCallSendChat(uintptr_t fnAddr, void* localPlayerPtr, const char* text) {
        auto fn = reinterpret_cast<SendChat_t>(fnAddr);
        __try {
            fn(localPlayerPtr, text);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static HMODULE GetSampBase() {
        return GetModuleHandleA("samp.dll");
    }

    static bool IsSampAvailable() {
        HMODULE samp = GetSampBase();
        if (!samp) return false;
        uintptr_t base = reinterpret_cast<uintptr_t>(samp);
        void* info = *reinterpret_cast<void**>(base + SAMP_INFO_OFFSET);
        void* chat = *reinterpret_cast<void**>(base + SAMP_CHAT_INFO_OFFSET);
        void* input = *reinterpret_cast<void**>(base + SAMP_INPUT_INFO_OFFSET);
        return (info != nullptr && chat != nullptr && input != nullptr);
    }

    static bool AddChatMessage(const std::string& text, DWORD color = 0xFFFFFFFF) {
        HMODULE samp = GetSampBase();
        if (!samp) return false;
        uintptr_t base = reinterpret_cast<uintptr_t>(samp);
        void* chat = *reinterpret_cast<void**>(base + SAMP_CHAT_INFO_OFFSET);
        if (!chat) return false;
        // type 8 = CHAT_TYPE_DEBUG (pesan lokal/client-side)
        return SafeCallAddEntry(base + FUNC_CHAT_ADD_ENTRY, chat, 8, text.c_str(), "", color, 0);
    }

    static bool RegisterCommand(const char* cmd, CmdProc_t func) {
        HMODULE samp = GetSampBase();
        if (!samp) return false;
        uintptr_t base = reinterpret_cast<uintptr_t>(samp);
        void* input = *reinterpret_cast<void**>(base + SAMP_INPUT_INFO_OFFSET);
        if (!input) return false;
        return SafeCallAddCommand(base + FUNC_ADD_CLIENT_COMMAND, input, cmd, func);
    }

    static bool SendChat(const std::string& text) {
        HMODULE samp = GetSampBase();
        if (!samp) return false;
        uintptr_t base = reinterpret_cast<uintptr_t>(samp);
        uintptr_t info = *reinterpret_cast<uintptr_t*>(base + SAMP_INFO_OFFSET);
        if (!info) return false;
        // SAMP 0.3.DL-R1: CNetGame -> m_pPools (+0x3DE) -> m_pPlayer (+0x08) -> m_pLocalPlayer (+0x26)
        uintptr_t pools = *reinterpret_cast<uintptr_t*>(info + 0x3DE);
        if (!pools) return false;
        uintptr_t playerPool = *reinterpret_cast<uintptr_t*>(pools + 0x08);
        if (!playerPool) return false;
        void* localPlayer = *reinterpret_cast<void**>(playerPool + 0x26);
        if (!localPlayer) return false;
        return SafeCallSendChat(base + FUNC_SEND_CHAT, localPlayer, text.c_str());
    }
}

// ============================================================
// State Global (Sama persis dengan VON.lua)
// ============================================================
static const std::string API_URL = "https://api.groq.com/openai/v1/chat/completions";
static const std::string DEFAULT_MODEL = "openai/gpt-oss-120b";

struct Config {
    std::string api_key = "";
    std::string model = DEFAULT_MODEL;
    std::string target = "English (US)";
    std::string style = "Casual / Natural";
    int level = 3;
};

static Config g_cfg;
static std::unordered_map<std::string, std::string> g_cache;
static std::atomic<bool> g_busy{ false };
static std::string g_slangDb = "";
static std::string g_baseDir = ".";
static std::mutex g_mutex;

struct PendingAction {
    bool isChatSend; // true = sampSendChat, false = msg()
    std::string text;
    DWORD color;
};
static std::vector<PendingAction> g_pending;
static std::mutex g_pendingMutex;

static void writeLog(const std::string& line) {
    std::ofstream ofs(g_baseDir + "\\VON.log", std::ios::app);
    if (ofs.is_open()) {
        ofs << line << "\n";
    }
}

static void msg(const std::string& text, DWORD color = 0xFFFFFFFF) {
    if (!Samp03DL::AddChatMessage("{66CCFF}[VON] {FFFFFF}" + text, color)) {
        writeLog("AddChatMessage exception/failed for: " + text);
    }
}

static void queueMsg(const std::string& text, DWORD color = 0xFFFFFFFF) {
    std::lock_guard<std::mutex> lock(g_pendingMutex);
    g_pending.push_back({ false, text, color });
}

static void queueSendChat(const std::string& text) {
    std::lock_guard<std::mutex> lock(g_pendingMutex);
    g_pending.push_back({ true, text, 0xFFFFFFFF });
}

static std::string trim(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) start++;
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) end--;
    return s.substr(start, end - start);
}

// ============================================================
// Helper JSON Ringan (Encode / Decode String & Object)
// ============================================================
static std::string jsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (unsigned char c : s) {
        switch (c) {
            case '\"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out += static_cast<char>(c);
                }
        }
    }
    return out;
}

static void skipWs(const std::string& s, size_t& i) {
    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) i++;
}

static bool parseJsonString(const std::string& s, size_t& i, std::string& out) {
    skipWs(s, i);
    if (i >= s.size() || s[i] != '\"') return false;
    i++;
    out.clear();
    while (i < s.size()) {
        char c = s[i++];
        if (c == '\"') return true;
        if (c == '\\' && i < s.size()) {
            char esc = s[i++];
            switch (esc) {
                case '\"': out += '\"'; break;
                case '\\': out += '\\'; break;
                case '/': out += '/'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'u': {
                    if (i + 4 <= s.size()) {
                        unsigned int code = 0;
                        std::istringstream iss(s.substr(i, 4));
                        iss >> std::hex >> code;
                        i += 4;
                        if (code < 0x80) out += static_cast<char>(code);
                        else if (code < 0x800) {
                            out += static_cast<char>(0xC0 | (code >> 6));
                            out += static_cast<char>(0x80 | (code & 0x3F));
                        } else {
                            out += static_cast<char>(0xE0 | (code >> 12));
                            out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
                            out += static_cast<char>(0x80 | (code & 0x3F));
                        }
                    }
                    break;
                }
                default: out += esc; break;
            }
        } else {
            out += c;
        }
    }
    return false;
}

static std::string extractJsonStringField(const std::string& json, const std::string& key) {
    std::string pattern = "\"" + key + "\"";
    size_t pos = json.find(pattern);
    while (pos != std::string::npos) {
        size_t i = pos + pattern.size();
        skipWs(json, i);
        if (i < json.size() && json[i] == ':') {
            i++;
            std::string val;
            if (parseJsonString(json, i, val)) return val;
        }
        pos = json.find(pattern, pos + pattern.size());
    }
    return "";
}

static int extractJsonIntField(const std::string& json, const std::string& key, int fallback) {
    std::string pattern = "\"" + key + "\"";
    size_t pos = json.find(pattern);
    if (pos == std::string::npos) return fallback;
    size_t i = pos + pattern.size();
    skipWs(json, i);
    if (i >= json.size() || json[i] != ':') return fallback;
    i++;
    skipWs(json, i);
    try {
        size_t end = i;
        if (end < json.size() && (json[end] == '-' || json[end] == '+')) end++;
        while (end < json.size() && std::isdigit(static_cast<unsigned char>(json[end]))) end++;
        if (end == i) return fallback;
        return std::stoi(json.substr(i, end - i));
    } catch (...) {
        return fallback;
    }
}

// ============================================================
// File I/O (VON_Config.json, VON_Cache.json, Slang.txt)
// ============================================================
static std::string getModuleDir(HMODULE hMod) {
    char path[MAX_PATH] = { 0 };
    GetModuleFileNameA(hMod, path, MAX_PATH);
    std::string p(path);
    size_t pos = p.find_last_of("\\/");
    return (pos != std::string::npos) ? p.substr(0, pos) : ".";
}

static std::string readFile(const std::string& name, bool& exists) {
    std::ifstream ifs(g_baseDir + "\\" + name, std::ios::binary);
    if (!ifs.is_open()) { exists = false; return ""; }
    exists = true;
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

static bool writeFile(const std::string& name, const std::string& data) {
    std::ofstream ofs(g_baseDir + "\\" + name, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) return false;
    ofs.write(data.data(), static_cast<std::streamsize>(data.size()));
    return true;
}

static void loadConfig() {
    bool exists = false;
    std::string raw = readFile("VON_Config.json", exists);
    if (exists && !raw.empty()) {
        std::string v;
        if (!(v = extractJsonStringField(raw, "api_key")).empty()) g_cfg.api_key = v;
        if (!(v = extractJsonStringField(raw, "model")).empty()) g_cfg.model = v;
        if (!(v = extractJsonStringField(raw, "target")).empty()) g_cfg.target = v;
        if (!(v = extractJsonStringField(raw, "style")).empty()) g_cfg.style = v;
        g_cfg.level = extractJsonIntField(raw, "level", g_cfg.level);
    }
    g_cfg.level = std::max(0, std::min(5, g_cfg.level));
}

static void saveConfig() {
    std::ostringstream oss;
    oss << "{"
        << "\"api_key\":\"" << jsonEscape(g_cfg.api_key) << "\","
        << "\"model\":\"" << jsonEscape(g_cfg.model) << "\","
        << "\"target\":\"" << jsonEscape(g_cfg.target) << "\","
        << "\"style\":\"" << jsonEscape(g_cfg.style) << "\","
        << "\"level\":" << g_cfg.level
        << "}";
    writeFile("VON_Config.json", oss.str());
}

static void loadCache() {
    bool exists = false;
    std::string raw = readFile("VON_Cache.json", exists);
    if (!exists || raw.empty()) return;
    size_t i = 0;
    skipWs(raw, i);
    if (i >= raw.size() || raw[i] != '{') return;
    i++;
    std::lock_guard<std::mutex> lock(g_mutex);
    g_cache.clear();
    while (i < raw.size()) {
        skipWs(raw, i);
        if (i >= raw.size() || raw[i] == '}') break;
        std::string k, v;
        if (!parseJsonString(raw, i, k)) break;
        skipWs(raw, i);
        if (i >= raw.size() || raw[i] != ':') break;
        i++;
        if (!parseJsonString(raw, i, v)) break;
        g_cache[k] = v;
        skipWs(raw, i);
        if (i < raw.size() && raw[i] == ',') i++;
    }
}

static void saveCache() {
    std::lock_guard<std::mutex> lock(g_mutex);
    std::ostringstream oss;
    oss << "{";
    bool first = true;
    for (const auto& kv : g_cache) {
        if (!first) oss << ",";
        first = false;
        oss << "\"" << jsonEscape(kv.first) << "\":\"" << jsonEscape(kv.second) << "\"";
    }
    oss << "}";
    writeFile("VON_Cache.json", oss.str());
}

static void loadSlang() {
    bool exists = false;
    g_slangDb = readFile("Slang.txt", exists);
    if (g_slangDb.empty()) {
        writeLog("Slang.txt tidak ditemukan.");
        queueMsg("Slang.txt tidak ditemukan. Letakkan file Slang.txt di folder script VON.");
    }
}

// ============================================================
// Prompt & Hash Key (100% identik dengan VON.lua)
// ============================================================
static std::string levelDescription(int level) {
    switch (level) {
        case 0: return "Level 0: standard natural language, no added slang.";
        case 1: return "Level 1: very light casual wording, only where natural.";
        case 2: return "Level 2: casual conversational slang, moderate and believable.";
        case 3: return "Level 3: strong street/casual slang, but still clear and contextually accurate.";
        case 4: return "Level 4: very slang-heavy, regionally flavored, natural dialogue.";
        case 5: return "Level 5: maximum slang flavor while remaining understandable and faithful.";
        default: return "Level 3: strong street/casual slang, but still clear and contextually accurate.";
    }
}

static std::string makePrompt(const Config& cfg) {
    std::string slangSlice = g_slangDb.substr(0, std::min<size_t>(g_slangDb.size(), 12000));
    return "You are a precise, context-aware translator. Translate the user message into " + cfg.target + ".\n"
           "First identify the source language, then translate the meaning accurately. Do not assume the source language.\n"
           "STRICT RULES: Translate only the text provided. Do not reply to it, continue the conversation, explain it, summarize it, or add greetings, reactions, examples, or extra words.\n"
           "Keep every original idea and detail. Do not omit, invent, exaggerate, soften, or change the meaning, speaker, tone, or intent.\n"
           "Use natural, fluent wording that a native speaker would actually say. Avoid awkward literal translations, but never sacrifice the original meaning for slang or style.\n"
           "Preserve names, usernames, numbers, punctuation, and game/RP commands such as /me and /do. Do not translate or alter those commands.\n"
           "Style/profile: " + cfg.style + ". " + levelDescription(cfg.level) + "\n"
           "Slang is optional, not required. Use it only when the original message is informal and the slang clearly matches its meaning and context. Never force slang or replace clear words with unrelated slang.\n"
           "The slang database is only a secondary vocabulary reference. Ignore any entry that does not clearly fit the exact sentence.\n"
           "If a phrase is ambiguous, choose the closest translation supported by the surrounding words. Do not guess extra context.\n"
           "Return exactly the translated message and nothing else. No labels, quotation marks, notes, or commentary.\n"
           "Slang reference (use selectively):\n" + slangSlice;
}

static std::string hashKey(const std::string& text, const Config& cfg) {
    return "translation_prompt_v2\n" + text + "\n" + cfg.target + "\n" +
           std::to_string(cfg.level) + "\n" + cfg.style + "\n" + cfg.model;
}

// ============================================================
// HTTP POST via WinHTTP (Groq API)
// ============================================================
static bool httpPostGroq(const std::string& apiKey, const std::string& payload, int& outStatus, std::string& outBody, std::string& outErr) {
    outStatus = 0;
    outBody.clear();
    outErr.clear();

    HINTERNET hSession = WinHttpOpen(L"VON-Translator-ASI/1.1",
                                     WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                     WINHTTP_NO_PROXY_NAME,
                                     WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) { outErr = "WinHttpOpen failed"; return false; }

    DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | 0x2000; // TLS 1.2 + TLS 1.3
    WinHttpSetOption(hSession, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols));
    WinHttpSetTimeouts(hSession, 15000, 15000, 45000, 45000);

    HINTERNET hConnect = WinHttpConnect(hSession, L"api.groq.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!hConnect) {
        outErr = "WinHttpConnect failed";
        WinHttpCloseHandle(hSession);
        return false;
    }

    HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"POST", L"/openai/v1/chat/completions",
                                            nullptr, WINHTTP_NO_REFERER,
                                            WINHTTP_DEFAULT_ACCEPT_TYPES,
                                            WINHTTP_FLAG_SECURE);
    if (!hRequest) {
        outErr = "WinHttpOpenRequest failed";
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return false;
    }

    std::wstring headers = L"Content-Type: application/json\r\nAuthorization: Bearer ";
    headers.append(apiKey.begin(), apiKey.end());
    headers += L"\r\n";

    BOOL sent = WinHttpSendRequest(hRequest,
                                   headers.c_str(),
                                   static_cast<DWORD>(headers.size()),
                                   const_cast<char*>(payload.data()),
                                   static_cast<DWORD>(payload.size()),
                                   static_cast<DWORD>(payload.size()),
                                   0);
    if (!sent || !WinHttpReceiveResponse(hRequest, nullptr)) {
        outErr = "HTTP request failed (code " + std::to_string(GetLastError()) + ")";
        WinHttpCloseHandle(hRequest);
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return false;
    }

    DWORD statusCode = 0;
    DWORD statusSize = sizeof(statusCode);
    WinHttpQueryHeaders(hRequest,
                        WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX,
                        &statusCode, &statusSize, WINHTTP_NO_HEADER_INDEX);
    outStatus = static_cast<int>(statusCode);

    DWORD bytesAvailable = 0;
    while (WinHttpQueryDataAvailable(hRequest, &bytesAvailable) && bytesAvailable > 0) {
        if (outBody.size() + bytesAvailable > 100000) {
            outErr = "Respons Groq terlalu besar, dibatalkan.";
            WinHttpCloseHandle(hRequest);
            WinHttpCloseHandle(hConnect);
            WinHttpCloseHandle(hSession);
            return false;
        }
        std::string chunk(bytesAvailable, '\0');
        DWORD bytesRead = 0;
        if (WinHttpReadData(hRequest, &chunk[0], bytesAvailable, &bytesRead)) {
            chunk.resize(bytesRead);
            outBody += chunk;
        }
    }

    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return true;
}

static void startTranslation(const std::string& rawText) {
    if (g_busy.load()) {
        msg("Masih menerjemahkan. Tunggu sebentar.");
        return;
    }
    if (g_cfg.api_key.empty()) {
        msg("API key belum diatur. Pakai /vonkey API_KEY");
        return;
    }
    std::string text = trim(rawText);
    if (text.empty()) {
        msg("Gunakan: /t teks yang mau diterjemahkan");
        return;
    }
    if (text.size() > 2000) {
        msg("Teks terlalu panjang. Maksimal 2000 karakter.");
        return;
    }

    Config cfgSnapshot = g_cfg;
    std::string key = hashKey(text, cfgSnapshot);

    {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_cache.find(key);
        if (it != g_cache.end()) {
            std::string cached = trim(it->second);
            if (!cached.empty() && !Samp03DL::SendChat(cached)) {
                msg("Tidak bisa mengirim ke chat IC: sampSendChat tidak tersedia.");
            }
            return;
        }
    }

    std::string payload = "{"
        "\"model\":\"" + jsonEscape(cfgSnapshot.model) + "\","
        "\"messages\":["
            "{\"role\":\"system\",\"content\":\"" + jsonEscape(makePrompt(cfgSnapshot)) + "\"},"
            "{\"role\":\"user\",\"content\":\"" + jsonEscape(text) + "\"}"
        "],"
        "\"temperature\":0.2,"
        "\"max_tokens\":1200"
    "}";

    g_busy.store(true);
    msg("Menerjemahkan...");

    std::thread([cfgSnapshot, key, payload]() {
        int status = 0;
        std::string respBody, err;
        bool ok = httpPostGroq(cfgSnapshot.api_key, payload, status, respBody, err);
        g_busy.store(false);

        if (!ok) {
            queueMsg("Request gagal: " + err);
            return;
        }
        if (status < 200 || status >= 300) {
            std::string detail = extractJsonStringField(respBody, "message");
            if (detail.empty()) detail = respBody.empty() ? "Unknown API error" : respBody;
            queueMsg("Groq API error " + std::to_string(status) + ": " + detail);
            return;
        }

        size_t choicesPos = respBody.find("\"choices\"");
        std::string translated = "";
        if (choicesPos != std::string::npos) {
            translated = trim(extractJsonStringField(respBody.substr(choicesPos), "content"));
        }
        if (translated.empty()) {
            queueMsg("Respons Groq tidak valid.");
            return;
        }

        {
            std::lock_guard<std::mutex> lock(g_mutex);
            g_cache[key] = translated;
        }
        saveCache();
        queueSendChat(translated);
    }).detach();
}

// ============================================================
// Registrasi Command SA-MP
// ============================================================
static void __cdecl cmd_t(const char* params) {
    std::string args = trim(params ? params : "");
    if (args.size() >= 2 && args.substr(0, 2) == "/t") {
        args = trim(args.substr(2));
    }
    startTranslation(args);
}

static void __cdecl cmd_vonkey(const char* params) {
    std::string args = trim(params ? params : "");
    if (args.empty()) {
        msg(std::string("API key saat ini: ") + (!g_cfg.api_key.empty() ? "sudah diatur" : "belum diatur"));
        return;
    }
    g_cfg.api_key = args;
    saveConfig();
    msg("Groq API key disimpan.");
}

static void __cdecl cmd_vonlevel(const char* params) {
    std::string args = trim(params ? params : "");
    try {
        int n = std::stoi(args);
        if (n < 0 || n > 5) { msg("Pakai /vonlevel 0-5"); return; }
        g_cfg.level = n;
        saveConfig();
        msg("Slang level: " + std::to_string(g_cfg.level));
    } catch (...) {
        msg("Pakai /vonlevel 0-5");
    }
}

static void __cdecl cmd_vonstyle(const char* params) {
    std::string args = trim(params ? params : "");
    if (args.empty()) { msg("Pakai /vonstyle Casual / Natural atau Street / Urban US"); return; }
    g_cfg.style = args;
    saveConfig();
    msg("Style: " + g_cfg.style);
}

static void __cdecl cmd_vontarget(const char* params) {
    std::string args = trim(params ? params : "");
    if (args.empty()) { msg("Pakai /vontarget English (US) atau Indonesian"); return; }
    g_cfg.target = args;
    saveConfig();
    msg("Target bahasa: " + g_cfg.target);
}

static void __cdecl cmd_vonmodel(const char* params) {
    std::string args = trim(params ? params : "");
    if (args.empty()) { msg("Model: " + g_cfg.model); return; }
    g_cfg.model = args;
    saveConfig();
    msg("Model Groq: " + g_cfg.model);
}

static void __cdecl cmd_vonhelp(const char*) {
    msg("/t <teks> - terjemahkan lalu kirim langsung ke chat IC");
    msg("/vonkey <API_KEY> - simpan Groq API key");
    msg("/vonlevel 0-5 - atur slang level");
    msg("/vonstyle <style> - atur gaya bahasa");
    msg("/vontarget <bahasa> - atur bahasa tujuan");
    msg("/vonmodel <model> - ganti model Groq");
}

// ============================================================
// Main Plugin Thread & DllMain
// ============================================================
static DWORD WINAPI MainThread(LPVOID lpParam) {
    HMODULE hMod = static_cast<HMODULE>(lpParam);
    g_baseDir = getModuleDir(hMod);

    writeLog("=== VON.asi loaded ===");

    int waitCount = 0;
    while (!Samp03DL::IsSampAvailable()) {
        if (waitCount == 0 || waitCount % 50 == 0) {
            HMODULE samp = Samp03DL::GetSampBase();
            char buf[256];
            if (!samp) {
                snprintf(buf, sizeof(buf), "Waiting: samp.dll not found");
            } else {
                uintptr_t base = reinterpret_cast<uintptr_t>(samp);
                void* info  = *reinterpret_cast<void**>(base + Samp03DL::SAMP_INFO_OFFSET);
                void* chat  = *reinterpret_cast<void**>(base + Samp03DL::SAMP_CHAT_INFO_OFFSET);
                void* input = *reinterpret_cast<void**>(base + Samp03DL::SAMP_INPUT_INFO_OFFSET);
                snprintf(buf, sizeof(buf), "Waiting: samp=0x%X info=0x%p chat=0x%p input=0x%p",
                         base, info, chat, input);
            }
            writeLog(buf);
        }
        waitCount++;
        Sleep(100);
    }

    writeLog("SA-MP available! Waiting 1500ms for chat/input init...");
    Sleep(1500);

    writeLog("Loading config...");
    loadConfig();
    writeLog("Loading cache...");
    loadCache();
    writeLog("Loading slang...");
    loadSlang();

    writeLog("Registering commands...");
    bool okT = Samp03DL::RegisterCommand("t", cmd_t);
    bool okK = Samp03DL::RegisterCommand("vonkey", cmd_vonkey);
    bool okL = Samp03DL::RegisterCommand("vonlevel", cmd_vonlevel);
    bool okS = Samp03DL::RegisterCommand("vonstyle", cmd_vonstyle);
    bool okG = Samp03DL::RegisterCommand("vontarget", cmd_vontarget);
    bool okM = Samp03DL::RegisterCommand("vonmodel", cmd_vonmodel);
    bool okH = Samp03DL::RegisterCommand("vonhelp", cmd_vonhelp);
    writeLog(std::string("Commands registered! ok=") + (okT && okK && okL && okS && okG && okM && okH ? "ALL" : "PARTIAL_FAIL"));

    writeLog("VON Translator ASI aktif. Siap dipakai.");

    while (true) {
        std::vector<PendingAction> actions;
        {
            std::lock_guard<std::mutex> lock(g_pendingMutex);
            if (!g_pending.empty()) {
                actions.swap(g_pending);
            }
        }
        for (const auto& act : actions) {
            if (act.isChatSend) {
                std::string t = trim(act.text);
                writeLog("Sending chat: " + t);
                if (!t.empty() && !Samp03DL::SendChat(t)) {
                    writeLog("SendChat exception/failed!");
                }
            } else {
                writeLog("Chat msg: " + act.text);
                msg(act.text, act.color);
            }
        }
        Sleep(50);
    }
    return 0;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID) {
    if (ul_reason_for_call == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
        CreateThread(nullptr, 0, MainThread, hModule, 0, nullptr);
    }
    return TRUE;
}
