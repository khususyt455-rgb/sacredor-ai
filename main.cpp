#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winhttp.h>
#include <wincrypt.h>
#include <d3d9.h>
#include <string>
#include <vector>
#include <map>
#include <regex>
#include <thread>
#include <mutex>
#include <sstream>
#include <fstream>
#include <algorithm>
#include <atomic>

#include "imgui.h"
#include "imgui_impl_dx9.h"
#include "imgui_impl_win32.h"
#include "kiero.h"

#include "sampapi/CChat.h"
#include "sampapi/CInput.h"
#include "sampapi/CGame.h"

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "d3d9.lib")

namespace samp = sampapi::v03dl;
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

// ============================================================
// CONFIG & STATE
// ============================================================
struct Config {
    bool enabled = true;
    std::string provider = "gemini";     // gemini, groq, openai, cloudflare, mistral
    std::string mode = "both";           // outgoing, incoming, both
    std::string grammar = "rp";          // off, basic, rp
    std::string actionStyle = "follow";  // follow, formal, casual
    std::string descStyle = "follow";    // follow, formal, casual
    std::string accent = "";
    std::string style = "";
    std::string traits = "";
    std::string apiKey = "";             // decrypted in memory
    std::string cfAccountId = "";
    std::string modelGemini = "gemini-2.0-flash";
    std::string modelGroq = "llama-3.1-8b-instant";
    std::string modelOpenAI = "gpt-4o-mini";
    std::string modelMistral = "mistral-small-latest";
};

struct CharacterProfile {
    std::string accent;
    std::string style;
    std::string traits;
    std::string grammar;
    std::string actionStyle;
    std::string descStyle;
};

static Config g_cfg;
static std::mutex g_cfgMutex;
static std::atomic<bool> g_showMenu{ false };
static bool g_imguiInit = false;
static HWND g_gameHwnd = nullptr;
static WNDPROC oWndProc = nullptr;

static char g_apiKeyInput[256] = "";
static char g_cfAccountInput[128] = "";
static char g_accentInput[128] = "";
static char g_styleInput[256] = "";
static char g_traitsInput[256] = "";
static int g_curProv = 0;
static int g_curMode = 2;
static int g_curGram = 2;

static std::string g_iniPath = "JGRPTranslator.ini";
static std::string g_profilesPath = "JGRPTranslator_profiles.ini";

// ============================================================
// SIMPLE JSON ESCAPE & EXTRACTOR (TANPA LIBRARY TAMBAHAN)
// ============================================================
static std::string JsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c >= 0x20) out += (char)c;
                break;
        }
    }
    return out;
}

static std::string JsonUnescape(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            char n = s[++i];
            if (n == 'n') out += ' ';
            else if (n == 'r') {}
            else if (n == 't') out += ' ';
            else if (n == '"') out += '"';
            else if (n == '\\') out += '\\';
            else if (n == '/') out += '/';
            else out += n;
        } else {
            out += s[i];
        }
    }
    size_t start = out.find_first_not_of(" \t\r\n");
    size_t end = out.find_last_not_of(" \t\r\n");
    if (start == std::string::npos) return "";
    return out.substr(start, end - start + 1);
}

static std::string ExtractJsonStringField(const std::string& json, const std::string& key) {
    std::string needle = "\"" + key + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return "";
    pos = json.find(':', pos + needle.size());
    if (pos == std::string::npos) return "";
    pos = json.find('"', pos + 1);
    if (pos == std::string::npos) return "";
    ++pos;
    std::string raw;
    bool escaped = false;
    for (size_t i = pos; i < json.size(); ++i) {
        char c = json[i];
        if (escaped) {
            raw += '\\';
            raw += c;
            escaped = false;
        } else if (c == '\\') {
            escaped = true;
        } else if (c == '"') {
            break;
        } else {
            raw += c;
        }
    }
    return JsonUnescape(raw);
}

static std::string ExtractTranslatedText(const std::string& provider, const std::string& json) {
    if (provider == "gemini") {
        size_t cand = json.find("\"candidates\"");
        if (cand != std::string::npos) {
            return ExtractJsonStringField(json.substr(cand), "text");
        }
        return ExtractJsonStringField(json, "text");
    }
    if (provider == "cloudflare") {
        return ExtractJsonStringField(json, "response");
    }
    size_t choices = json.find("\"choices\"");
    if (choices != std::string::npos) {
        return ExtractJsonStringField(json.substr(choices), "content");
    }
    return ExtractJsonStringField(json, "content");
}

// ============================================================
// WINDOWS DPAPI PROTECTION
// ============================================================
static std::string Base64Encode(const BYTE* data, DWORD len) {
    DWORD outLen = 0;
    CryptBinaryToStringA(data, len, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &outLen);
    std::string out(outLen, '\0');
    CryptBinaryToStringA(data, len, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, &out[0], &outLen);
    if (!out.empty() && out.back() == '\0') out.pop_back();
    return out;
}

static std::vector<BYTE> Base64Decode(const std::string& b64) {
    DWORD outLen = 0;
    CryptStringToBinaryA(b64.c_str(), 0, CRYPT_STRING_BASE64, nullptr, &outLen, nullptr, nullptr);
    std::vector<BYTE> out(outLen);
    if (outLen > 0)
        CryptStringToBinaryA(b64.c_str(), 0, CRYPT_STRING_BASE64, out.data(), &outLen, nullptr, nullptr);
    return out;
}

static std::string ProtectSecret(const std::string& plain) {
    if (plain.empty()) return "";
    DATA_BLOB in{ (DWORD)plain.size(), (BYTE*)plain.data() };
    DATA_BLOB out{};
    if (!CryptProtectData(&in, L"JGRPTranslatorKey", nullptr, nullptr, nullptr, 0, &out))
        return "";
    std::string enc = Base64Encode(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return enc;
}

static std::string UnprotectSecret(const std::string& enc) {
    if (enc.empty()) return "";
    auto raw = Base64Decode(enc);
    if (raw.empty()) return "";
    DATA_BLOB in{ (DWORD)raw.size(), raw.data() };
    DATA_BLOB out{};
    if (!CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, 0, &out))
        return "";
    std::string plain((char*)out.pbData, out.cbData);
    LocalFree(out.pbData);
    return plain;
}

static std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(n > 0 ? n - 1 : 0, L'\0');
    if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], n);
    return w;
}

// ============================================================
// CONFIG & PROFIL
// ============================================================
static void SyncUiFromConfig() {
    strncpy_s(g_accentInput, g_cfg.accent.c_str(), sizeof(g_accentInput) - 1);
    strncpy_s(g_styleInput, g_cfg.style.c_str(), sizeof(g_styleInput) - 1);
    strncpy_s(g_traitsInput, g_cfg.traits.c_str(), sizeof(g_traitsInput) - 1);
    strncpy_s(g_cfAccountInput, g_cfg.cfAccountId.c_str(), sizeof(g_cfAccountInput) - 1);

    if (g_cfg.provider == "gemini") g_curProv = 0;
    else if (g_cfg.provider == "groq") g_curProv = 1;
    else if (g_cfg.provider == "openai") g_curProv = 2;
    else if (g_cfg.provider == "cloudflare") g_curProv = 3;
    else if (g_cfg.provider == "mistral") g_curProv = 4;

    if (g_cfg.mode == "outgoing") g_curMode = 0;
    else if (g_cfg.mode == "incoming") g_curMode = 1;
    else g_curMode = 2;

    if (g_cfg.grammar == "off") g_curGram = 0;
    else if (g_cfg.grammar == "basic") g_curGram = 1;
    else g_curGram = 2;
}

static void SaveConfig() {
    std::lock_guard<std::mutex> lock(g_cfgMutex);
    WritePrivateProfileStringA("General", "Enabled", g_cfg.enabled ? "1" : "0", g_iniPath.c_str());
    WritePrivateProfileStringA("General", "Provider", g_cfg.provider.c_str(), g_iniPath.c_str());
    WritePrivateProfileStringA("General", "Mode", g_cfg.mode.c_str(), g_iniPath.c_str());
    WritePrivateProfileStringA("General", "Grammar", g_cfg.grammar.c_str(), g_iniPath.c_str());
    WritePrivateProfileStringA("General", "ActionStyle", g_cfg.actionStyle.c_str(), g_iniPath.c_str());
    WritePrivateProfileStringA("General", "DescriptionStyle", g_cfg.descStyle.c_str(), g_iniPath.c_str());
    WritePrivateProfileStringA("General", "Accent", g_cfg.accent.c_str(), g_iniPath.c_str());
    WritePrivateProfileStringA("General", "Style", g_cfg.style.c_str(), g_iniPath.c_str());
    WritePrivateProfileStringA("General", "Traits", g_cfg.traits.c_str(), g_iniPath.c_str());
    WritePrivateProfileStringA("General", "ProtectedApiKey", ProtectSecret(g_cfg.apiKey).c_str(), g_iniPath.c_str());
    WritePrivateProfileStringA("Endpoints", "CloudflareAccountId", g_cfg.cfAccountId.c_str(), g_iniPath.c_str());
}

static void LoadConfig() {
    std::lock_guard<std::mutex> lock(g_cfgMutex);
    char buf[512];
    g_cfg.enabled = GetPrivateProfileIntA("General", "Enabled", 1, g_iniPath.c_str()) != 0;
    GetPrivateProfileStringA("General", "Provider", "gemini", buf, sizeof(buf), g_iniPath.c_str()); g_cfg.provider = buf;
    GetPrivateProfileStringA("General", "Mode", "both", buf, sizeof(buf), g_iniPath.c_str()); g_cfg.mode = buf;
    GetPrivateProfileStringA("General", "Grammar", "rp", buf, sizeof(buf), g_iniPath.c_str()); g_cfg.grammar = buf;
    GetPrivateProfileStringA("General", "ActionStyle", "follow", buf, sizeof(buf), g_iniPath.c_str()); g_cfg.actionStyle = buf;
    GetPrivateProfileStringA("General", "DescriptionStyle", "follow", buf, sizeof(buf), g_iniPath.c_str()); g_cfg.descStyle = buf;
    GetPrivateProfileStringA("General", "Accent", "", buf, sizeof(buf), g_iniPath.c_str()); g_cfg.accent = buf;
    GetPrivateProfileStringA("General", "Style", "", buf, sizeof(buf), g_iniPath.c_str()); g_cfg.style = buf;
    GetPrivateProfileStringA("General", "Traits", "", buf, sizeof(buf), g_iniPath.c_str()); g_cfg.traits = buf;
    GetPrivateProfileStringA("General", "ProtectedApiKey", "", buf, sizeof(buf), g_iniPath.c_str());
    g_cfg.apiKey = UnprotectSecret(buf);

    GetPrivateProfileStringA("Endpoints", "ModelGemini", "gemini-2.0-flash", buf, sizeof(buf), g_iniPath.c_str()); g_cfg.modelGemini = buf;
    GetPrivateProfileStringA("Endpoints", "ModelGroq", "llama-3.1-8b-instant", buf, sizeof(buf), g_iniPath.c_str()); g_cfg.modelGroq = buf;
    GetPrivateProfileStringA("Endpoints", "ModelOpenAI", "gpt-4o-mini", buf, sizeof(buf), g_iniPath.c_str()); g_cfg.modelOpenAI = buf;
    GetPrivateProfileStringA("Endpoints", "ModelMistral", "mistral-small-latest", buf, sizeof(buf), g_iniPath.c_str()); g_cfg.modelMistral = buf;
    GetPrivateProfileStringA("Endpoints", "CloudflareAccountId", "", buf, sizeof(buf), g_iniPath.c_str()); g_cfg.cfAccountId = buf;

    SyncUiFromConfig();
}

static void SaveProfile(const std::string& name) {
    WritePrivateProfileStringA(name.c_str(), "Accent", g_cfg.accent.c_str(), g_profilesPath.c_str());
    WritePrivateProfileStringA(name.c_str(), "Style", g_cfg.style.c_str(), g_profilesPath.c_str());
    WritePrivateProfileStringA(name.c_str(), "Traits", g_cfg.traits.c_str(), g_profilesPath.c_str());
    WritePrivateProfileStringA(name.c_str(), "Grammar", g_cfg.grammar.c_str(), g_profilesPath.c_str());
    WritePrivateProfileStringA(name.c_str(), "ActionStyle", g_cfg.actionStyle.c_str(), g_profilesPath.c_str());
    WritePrivateProfileStringA(name.c_str(), "DescriptionStyle", g_cfg.descStyle.c_str(), g_profilesPath.c_str());
}

static bool LoadProfile(const std::string& name) {
    char buf[256];
    GetPrivateProfileStringA(name.c_str(), "Grammar", "", buf, sizeof(buf), g_profilesPath.c_str());
    if (buf[0] == '\0') return false;
    g_cfg.grammar = buf;
    GetPrivateProfileStringA(name.c_str(), "Accent", "", buf, sizeof(buf), g_profilesPath.c_str()); g_cfg.accent = buf;
    GetPrivateProfileStringA(name.c_str(), "Style", "", buf, sizeof(buf), g_profilesPath.c_str()); g_cfg.style = buf;
    GetPrivateProfileStringA(name.c_str(), "Traits", "", buf, sizeof(buf), g_profilesPath.c_str()); g_cfg.traits = buf;
    GetPrivateProfileStringA(name.c_str(), "ActionStyle", "follow", buf, sizeof(buf), g_profilesPath.c_str()); g_cfg.actionStyle = buf;
    GetPrivateProfileStringA(name.c_str(), "DescriptionStyle", "follow", buf, sizeof(buf), g_profilesPath.c_str()); g_cfg.descStyle = buf;
    SyncUiFromConfig();
    SaveConfig();
    return true;
}

static void DeleteProfile(const std::string& name) {
    WritePrivateProfileStringA(name.c_str(), nullptr, nullptr, g_profilesPath.c_str());
}

static std::vector<std::string> ListProfiles() {
    std::vector<std::string> names;
    char buf[4096] = {};
    DWORD len = GetPrivateProfileSectionNamesA(buf, sizeof(buf), g_profilesPath.c_str());
    for (char* p = buf; *p && (DWORD)(p - buf) < len; p += strlen(p) + 1) {
        names.emplace_back(p);
    }
    return names;
}

// ============================================================
// FILTER & ENTITY PROTECTION
// ============================================================
static bool IsServerOrSystemMessage(const std::string& text) {
    static const std::vector<std::string> skipPrefixes = {
        "[INFO]", "[ERROR]", "[SERVER]", "[CMD]", "[WARN]", "[JGRP-TR]", "[TR]",
        "SERVER:", "USAGE:", "AdmCmd:", "((", "* You ", "Info:"
    };
    for (const auto& prefix : skipPrefixes) {
        if (text.rfind(prefix, 0) == 0) return true;
    }
    return false;
}

static std::string ProtectEntities(const std::string& input, std::vector<std::string>& saved) {
    std::regex pattern(R"((Mask_\d+|ID\s*\d+|\$\d[\d,.]*|\b\d{3,}\b))");
    std::string result;
    std::sregex_iterator it(input.begin(), input.end(), pattern);
    std::sregex_iterator end;
    size_t last = 0;
    for (; it != end; ++it) {
        result += input.substr(last, it->position() - last);
        saved.push_back(it->str());
        result += "__ENT" + std::to_string(saved.size() - 1) + "__";
        last = it->position() + it->length();
    }
    result += input.substr(last);
    return result;
}

static std::string RestoreEntities(std::string text, const std::vector<std::string>& saved) {
    for (size_t i = 0; i < saved.size(); ++i) {
        std::string token = "__ENT" + std::to_string(i) + "__";
        size_t pos;
        while ((pos = text.find(token)) != std::string::npos) {
            text.replace(pos, token.size(), saved[i]);
        }
    }
    return text;
}

// ============================================================
// WINHTTP & TRANSLATE FUNCTION
// ============================================================
static std::string BuildSystemPrompt(const Config& c, const std::string& cmdType, bool isIncoming) {
    std::ostringstream ss;
    if (isIncoming) {
        ss << "Translate this incoming GTA SA-MP roleplay chat message to natural Indonesian. ";
    } else {
        ss << "Translate this outgoing GTA SA-MP roleplay chat message to natural English. ";
    }
    ss << "Preserve all __ENTx__ tokens, player names, vehicles, locations, and numbers verbatim. ";
    ss << "Grammar mode: " << c.grammar << ". ";
    if (cmdType == "/me") ss << "Action style: " << c.actionStyle << ". ";
    if (cmdType == "/do") ss << "Description style: " << c.descStyle << ". ";
    if (!c.accent.empty()) ss << "Use single accent: " << c.accent << ". ";
    if (!c.style.empty()) ss << "Speaking style: " << c.style << ". ";
    if (!c.traits.empty()) ss << "Character traits: " << c.traits << ". ";
    ss << "Return ONLY the translated sentence with no quotes or explanation.";
    return ss.str();
}

static std::string WinHttpPost(const std::wstring& host, const std::wstring& path,
                               const std::string& body, const std::wstring& headers) {
    HINTERNET hSession = WinHttpOpen(L"JGRPTranslator/15.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, nullptr, nullptr, 0);
    if (!hSession) return "";
    WinHttpSetTimeouts(hSession, 5000, 5000, 10000, 10000);
    HINTERNET hConnect = WinHttpConnect(hSession, host.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!hConnect) { WinHttpCloseHandle(hSession); return ""; }
    HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"POST", path.c_str(), nullptr,
                                            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!hRequest) { WinHttpCloseHandle(hConnect); WinHttpCloseHandle(hSession); return ""; }

    BOOL ok = WinHttpSendRequest(hRequest, headers.c_str(), (DWORD)-1,
                                 (LPVOID)body.data(), (DWORD)body.size(), (DWORD)body.size(), 0);
    std::string response;
    if (ok && WinHttpReceiveResponse(hRequest, nullptr)) {
        DWORD avail = 0;
        while (WinHttpQueryDataAvailable(hRequest, &avail) && avail > 0) {
            std::string chunk(avail, '\0');
            DWORD read = 0;
            WinHttpReadData(hRequest, &chunk[0], avail, &read);
            chunk.resize(read);
            response += chunk;
        }
    }
    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return response;
}

static std::string TranslateText(const std::string& rawText, const std::string& cmdType, bool isIncoming) {
    Config c;
    {
        std::lock_guard<std::mutex> lock(g_cfgMutex);
        c = g_cfg;
    }
    if (!c.enabled || c.apiKey.empty() || rawText.empty()) return "";

    std::vector<std::string> saved;
    std::string protectedText = ProtectEntities(rawText, saved);
    std::string sysPrompt = BuildSystemPrompt(c, cmdType, isIncoming);
    std::string resp;

    if (c.provider == "gemini") {
        std::wstring host = L"generativelanguage.googleapis.com";
        std::wstring path = L"/v1beta/models/" + Utf8ToWide(c.modelGemini) + L":generateContent?key=" + Utf8ToWide(c.apiKey);
        std::string body = "{\"contents\":[{\"parts\":[{\"text\":\"" +
            JsonEscape(sysPrompt + "\n\nText: " + protectedText) + "\"}]}]}";
        resp = WinHttpPost(host, path, body, L"Content-Type: application/json\r\n");
    } else if (c.provider == "groq") {
        std::wstring headers = L"Content-Type: application/json\r\nAuthorization: Bearer " + Utf8ToWide(c.apiKey) + L"\r\n";
        std::string body = "{\"model\":\"" + JsonEscape(c.modelGroq) + "\",\"messages\":[{\"role\":\"system\",\"content\":\"" +
            JsonEscape(sysPrompt) + "\"},{\"role\":\"user\",\"content\":\"" + JsonEscape(protectedText) + "\"}]}";
        resp = WinHttpPost(L"api.groq.com", L"/openai/v1/chat/completions", body, headers);
    } else if (c.provider == "openai") {
        std::wstring headers = L"Content-Type: application/json\r\nAuthorization: Bearer " + Utf8ToWide(c.apiKey) + L"\r\n";
        std::string body = "{\"model\":\"" + JsonEscape(c.modelOpenAI) + "\",\"messages\":[{\"role\":\"system\",\"content\":\"" +
            JsonEscape(sysPrompt) + "\"},{\"role\":\"user\",\"content\":\"" + JsonEscape(protectedText) + "\"}]}";
        resp = WinHttpPost(L"api.openai.com", L"/v1/chat/completions", body, headers);
    } else if (c.provider == "mistral") {
        std::wstring headers = L"Content-Type: application/json\r\nAuthorization: Bearer " + Utf8ToWide(c.apiKey) + L"\r\n";
        std::string body = "{\"model\":\"" + JsonEscape(c.modelMistral) + "\",\"messages\":[{\"role\":\"system\",\"content\":\"" +
            JsonEscape(sysPrompt) + "\"},{\"role\":\"user\",\"content\":\"" + JsonEscape(protectedText) + "\"}]}";
        resp = WinHttpPost(L"api.mistral.ai", L"/v1/chat/completions", body, headers);
    } else if (c.provider == "cloudflare" && !c.cfAccountId.empty()) {
        std::wstring headers = L"Content-Type: application/json\r\nAuthorization: Bearer " + Utf8ToWide(c.apiKey) + L"\r\n";
        std::wstring path = L"/client/v4/accounts/" + Utf8ToWide(c.cfAccountId) + L"/ai/run/@cf/meta/llama-3.1-8b-instruct";
        std::string body = "{\"messages\":[{\"role\":\"system\",\"content\":\"" +
            JsonEscape(sysPrompt) + "\"},{\"role\":\"user\",\"content\":\"" + JsonEscape(protectedText) + "\"}]}";
        resp = WinHttpPost(L"api.cloudflare.com", path, body, headers);
    }

    if (resp.empty()) return "";
    std::string translated = ExtractTranslatedText(c.provider, resp);
    if (translated.empty()) return "";
    return RestoreEntities(translated, saved);
}

// ============================================================
// CHAT & SEND HELPERS (BYPASS HOOK)
// ============================================================
static std::atomic<bool> g_bypassSend{ false };
static std::atomic<bool> g_bypassChat{ false };

static void AddChat(const std::string& msg) {
    if (auto chat = samp::RefChat()) {
        g_bypassChat = true;
        chat->AddMessage(0x00FFCCFF, ("[JGRP-TR] " + msg).c_str());
        g_bypassChat = false;
    }
}

static void SendRawToServer(const std::string& text) {
    if (auto input = samp::RefInputBox()) {
        g_bypassSend = true;
        input->Send(text.c_str());
        g_bypassSend = false;
    }
}

// ============================================================
// INLINE HOOK 5-BYTE UNTUK CInput::Send & CChat::AddMessage
// ============================================================
template<typename Fn>
struct SimpleHook {
    BYTE* target = nullptr;
    BYTE saved[5]{};
    Fn original = nullptr;
    bool installed = false;

    void Install(void* targetFn, void* detourFn) {
        if (installed || !targetFn) return;
        target = (BYTE*)targetFn;
        memcpy(saved, target, 5);
        DWORD oldProt = 0;
        VirtualProtect(target, 5, PAGE_EXECUTE_READWRITE, &oldProt);
        target[0] = 0xE9;
        *(DWORD*)(target + 1) = (DWORD)((BYTE*)detourFn - target - 5);
        VirtualProtect(target, 5, oldProt, &oldProt);
        installed = true;
    }

    void Restore() {
        if (!installed) return;
        DWORD oldProt = 0;
        VirtualProtect(target, 5, PAGE_EXECUTE_READWRITE, &oldProt);
        memcpy(target, saved, 5);
        VirtualProtect(target, 5, oldProt, &oldProt);
    }

    void Reapply(void* detourFn) {
        if (!installed) return;
        DWORD oldProt = 0;
        VirtualProtect(target, 5, PAGE_EXECUTE_READWRITE, &oldProt);
        target[0] = 0xE9;
        *(DWORD*)(target + 1) = (DWORD)((BYTE*)detourFn - target - 5);
        VirtualProtect(target, 5, oldProt, &oldProt);
    }
};

using InputSendFn = void(__thiscall*)(samp::CInput*, const char*);
using ChatAddMsgFn = void(__thiscall*)(samp::CChat*, unsigned long, const char*);

static SimpleHook<InputSendFn> g_hookSend;
static SimpleHook<ChatAddMsgFn> g_hookChat;
static std::mutex g_sendHookMutex;
static std::mutex g_chatHookMutex;

static void __fastcall hkInputSend(samp::CInput* thisPtr, void*, const char* text) {
    if (!text || text[0] == '\0') return;
    std::string s(text);

    bool shouldTranslate = false;
    std::string cmdType;
    std::string payload = s;

    if (!g_bypassSend && g_cfg.enabled && !g_cfg.apiKey.empty() &&
        (g_cfg.mode == "outgoing" || g_cfg.mode == "both")) {
        if (s[0] != '/') {
            shouldTranslate = true;
            cmdType = "";
        } else if (s.rfind("/me ", 0) == 0) {
            shouldTranslate = true;
            cmdType = "/me";
            payload = s.substr(4);
        } else if (s.rfind("/do ", 0) == 0) {
            shouldTranslate = true;
            cmdType = "/do";
            payload = s.substr(4);
        }
    }

    if (shouldTranslate && !payload.empty()) {
        std::thread([cmdType, payload, s]() {
            std::string tr = TranslateText(payload, cmdType, false);
            if (!tr.empty()) {
                std::string out = cmdType.empty() ? tr : (cmdType + " " + tr);
                SendRawToServer(out);
            } else {
                SendRawToServer(s);
            }
        }).detach();
        return;
    }

    std::lock_guard<std::mutex> lock(g_sendHookMutex);
    g_hookSend.Restore();
    ((InputSendFn)g_hookSend.target)(thisPtr, text);
    g_hookSend.Reapply((void*)hkInputSend);
}

static void __fastcall hkChatAddMessage(samp::CChat* thisPtr, void*, unsigned long color, const char* text) {
    {
        std::lock_guard<std::mutex> lock(g_chatHookMutex);
        g_hookChat.Restore();
        ((ChatAddMsgFn)g_hookChat.target)(thisPtr, color, text);
        g_hookChat.Reapply((void*)hkChatAddMessage);
    }

    if (!text || g_bypassChat || !g_cfg.enabled || g_cfg.apiKey.empty()) return;
    if (g_cfg.mode != "incoming" && g_cfg.mode != "both") return;

    std::string s(text);
    if (IsServerOrSystemMessage(s)) return;
    size_t sep = s.find(": ");
    if (sep == std::string::npos || sep == 0) return;

    std::string msgBody = s.substr(sep + 2);
    if (msgBody.size() < 2) return;

    std::thread([msgBody, color]() {
        std::string tr = TranslateText(msgBody, "", true);
        if (!tr.empty() && tr != msgBody) {
            if (auto chat = samp::RefChat()) {
                g_bypassChat = true;
                chat->AddMessage(color, ("[TR] " + tr).c_str());
                g_bypassChat = false;
            }
        }
    }).detach();
}

// ============================================================
// SA-MP COMMAND HANDLERS
// ============================================================
static void ToggleMenu() {
    bool next = !g_showMenu.load();
    g_showMenu.store(next);
    if (auto game = samp::RefGame()) {
        game->SetCursorMode(next ? samp::CURSOR_LOCKCAM : samp::CURSOR_NONE, !next);
    }
}

static void __cdecl CmdNaren(const char*) {
    ToggleMenu();
}

static void __cdecl CmdGrammar(const char* params) {
    std::string arg = params ? params : "";
    if (arg == "off" || arg == "basic" || arg == "rp") {
        g_cfg.grammar = arg;
        SyncUiFromConfig();
        SaveConfig();
        AddChat("Grammar diatur ke: " + arg);
    } else {
        AddChat("Penggunaan: /ngrammar off | basic | rp");
    }
}

static void __cdecl CmdAction(const char* params) {
    std::string arg = params ? params : "";
    if (arg == "follow" || arg == "formal" || arg == "casual") {
        g_cfg.actionStyle = arg;
        SaveConfig();
        AddChat("Style /me diatur ke: " + arg);
    } else {
        AddChat("Penggunaan: /naction follow | formal | casual");
    }
}

static void __cdecl CmdDescription(const char* params) {
    std::string arg = params ? params : "";
    if (arg == "follow" || arg == "formal" || arg == "casual") {
        g_cfg.descStyle = arg;
        SaveConfig();
        AddChat("Style /do diatur ke: " + arg);
    } else {
        AddChat("Penggunaan: /ndescription follow | formal | casual");
    }
}

static void __cdecl CmdUbah(const char* params) {
    std::string arg = params ? params : "";
    if (arg == "reset") {
        g_cfg.accent.clear();
        SyncUiFromConfig();
        SaveConfig();
        AddChat("Aksen direset.");
    } else if (!arg.empty()) {
        g_cfg.accent = arg;
        SyncUiFromConfig();
        SaveConfig();
        AddChat("Aksen diatur ke: " + arg);
    } else {
        AddChat("Penggunaan: /ubah [Aksen] atau /ubah reset");
    }
}

static void __cdecl CmdGaya(const char* params) {
    std::string arg = params ? params : "";
    g_cfg.style = arg;
    SyncUiFromConfig();
    SaveConfig();
    AddChat("Gaya bicara diatur ke: " + (arg.empty() ? "(kosong)" : arg));
}

static void __cdecl CmdSifat(const char* params) {
    std::string arg = params ? params : "";
    g_cfg.traits = arg;
    SyncUiFromConfig();
    SaveConfig();
    AddChat("Sifat karakter diatur ke: " + (arg.empty() ? "(kosong)" : arg));
}

static void __cdecl CmdPreset(const char* params) {
    std::string arg = params ? params : "";
    if (arg == "gangster") {
        g_cfg.accent = "American";
        g_cfg.style = "Casual Street Gangster";
        g_cfg.traits = "Santai, blak-blakan, slang jalanan";
        g_cfg.actionStyle = "casual";
        g_cfg.descStyle = "casual";
    } else if (arg == "police") {
        g_cfg.accent = "American";
        g_cfg.style = "Formal Law Enforcement";
        g_cfg.traits = "Tegas, profesional, singkat";
        g_cfg.actionStyle = "formal";
        g_cfg.descStyle = "formal";
    } else if (arg == "biker") {
        g_cfg.accent = "American";
        g_cfg.style = "Rough Biker Club";
        g_cfg.traits = "Tenang, keras, loyal";
        g_cfg.actionStyle = "casual";
        g_cfg.descStyle = "follow";
    } else {
        AddChat("Penggunaan: /npreset gangster | police | biker");
        return;
    }
    SyncUiFromConfig();
    SaveConfig();
    AddChat("Preset aktif: " + arg);
}

static void __cdecl CmdProfil(const char* params) {
    std::istringstream iss(params ? params : "");
    std::string sub, name;
    iss >> sub >> name;
    if (sub == "save" && !name.empty()) {
        SaveProfile(name);
        AddChat("Profil disimpan: " + name);
    } else if (sub == "load" && !name.empty()) {
        if (LoadProfile(name)) AddChat("Profil dimuat: " + name);
        else AddChat("Profil tidak ditemukan: " + name);
    } else if (sub == "delete" && !name.empty()) {
        DeleteProfile(name);
        AddChat("Profil dihapus: " + name);
    } else if (sub == "list") {
        auto list = ListProfiles();
        if (list.empty()) {
            AddChat("Belum ada profil tersimpan.");
        } else {
            std::string joined;
            for (size_t i = 0; i < list.size(); ++i) {
                if (i) joined += ", ";
                joined += list[i];
            }
            AddChat("Profil: " + joined);
        }
    } else {
        AddChat("Penggunaan: /nprofil save|load|delete|list [NAMA]");
    }
}

// ============================================================
// WNDPROC & D3D9 IMGUI HOOK (/naren)
// ============================================================
static LRESULT CALLBACK hkWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (g_showMenu.load()) {
        if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam))
            return true;
    }
    return CallWindowProcA(oWndProc, hWnd, msg, wParam, lParam);
}

typedef HRESULT(__stdcall* EndSceneFn)(LPDIRECT3DDEVICE9);
typedef HRESULT(__stdcall* ResetFn)(LPDIRECT3DDEVICE9, D3DPRESENT_PARAMETERS*);
static EndSceneFn oEndScene = nullptr;
static ResetFn oReset = nullptr;

static HRESULT __stdcall hkReset(LPDIRECT3DDEVICE9 pDevice, D3DPRESENT_PARAMETERS* pParams) {
    if (g_imguiInit) ImGui_ImplDX9_InvalidateDeviceObjects();
    HRESULT hr = oReset(pDevice, pParams);
    if (g_imguiInit && SUCCEEDED(hr)) ImGui_ImplDX9_CreateDeviceObjects();
    return hr;
}

static HRESULT __stdcall hkEndScene(LPDIRECT3DDEVICE9 pDevice) {
    if (!g_imguiInit) {
        D3DDEVICE_CREATION_PARAMETERS cp{};
        if (SUCCEEDED(pDevice->GetCreationParameters(&cp)) && cp.hFocusWindow) {
            g_gameHwnd = cp.hFocusWindow;
            ImGui::CreateContext();
            ImGuiIO& io = ImGui::GetIO();
            io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
            ImGui::StyleColorsDark();
            ImGui_ImplWin32_Init(g_gameHwnd);
            ImGui_ImplDX9_Init(pDevice);
            oWndProc = (WNDPROC)SetWindowLongPtrA(g_gameHwnd, GWLP_WNDPROC, (LONG_PTR)hkWndProc);
            g_imguiInit = true;
        }
    }

    if (g_imguiInit && g_showMenu.load()) {
        ImGui_ImplDX9_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

        ImGui::SetNextWindowSize(ImVec2(440, 420), ImGuiCond_FirstUseEver);
        ImGui::SetNextWindowPos(ImVec2(200, 120), ImGuiCond_FirstUseEver);

        bool open = true;
        if (ImGui::Begin("JGRP Translator V15.00 (/naren)", &open)) {
            ImGui::Checkbox("Aktifkan Translator", &g_cfg.enabled);

            const char* providers[] = { "gemini", "groq", "openai", "cloudflare", "mistral" };
            if (ImGui::Combo("Provider", &g_curProv, providers, 5)) g_cfg.provider = providers[g_curProv];

            const char* modes[] = { "outgoing", "incoming", "both" };
            if (ImGui::Combo("Mode", &g_curMode, modes, 3)) g_cfg.mode = modes[g_curMode];

            const char* grammars[] = { "off", "basic", "rp" };
            if (ImGui::Combo("Grammar", &g_curGram, grammars, 3)) g_cfg.grammar = grammars[g_curGram];

            ImGui::Separator();
            ImGui::InputText("Aksen", g_accentInput, sizeof(g_accentInput));
            ImGui::InputText("Gaya Bicara", g_styleInput, sizeof(g_styleInput));
            ImGui::InputText("Sifat", g_traitsInput, sizeof(g_traitsInput));
            ImGui::InputText("API Key (DPAPI)", g_apiKeyInput, sizeof(g_apiKeyInput), ImGuiInputTextFlags_Password);
            if (g_curProv == 3) {
                ImGui::InputText("Cloudflare Account ID", g_cfAccountInput, sizeof(g_cfAccountInput));
            }

            if (ImGui::Button("Simpan Pengaturan")) {
                g_cfg.accent = g_accentInput;
                g_cfg.style = g_styleInput;
                g_cfg.traits = g_traitsInput;
                g_cfg.cfAccountId = g_cfAccountInput;
                if (g_apiKeyInput[0] != '\0') g_cfg.apiKey = g_apiKeyInput;
                SaveConfig();
                AddChat("Pengaturan disimpan ke JGRPTranslator.ini");
            }
            ImGui::SameLine();
            ImGui::TextDisabled(g_cfg.apiKey.empty() ? "Status: API Key KOSONG" : "Status: API Key OK");
        }
        ImGui::End();

        if (!open) {
            g_showMenu.store(false);
            if (auto game = samp::RefGame()) game->SetCursorMode(samp::CURSOR_NONE, 1);
        }

        ImGui::EndFrame();
        ImGui::Render();
        ImGui_ImplDX9_RenderDrawData(ImGui::GetDrawData());
    }

    return oEndScene(pDevice);
}

// ============================================================
// INIT THREAD
// ============================================================
static DWORD WINAPI MainThread(LPVOID) {
    LoadConfig();
    while (!samp::RefInputBox() || !samp::RefChat()) Sleep(250);

    auto input = samp::RefInputBox();
    input->AddCommand("naren", CmdNaren);
    input->AddCommand("ngrammar", CmdGrammar);
    input->AddCommand("naction", CmdAction);
    input->AddCommand("ndescription", CmdDescription);
    input->AddCommand("ubah", CmdUbah);
    input->AddCommand("ngaya", CmdGaya);
    input->AddCommand("nsifat", CmdSifat);
    input->AddCommand("npreset", CmdPreset);
    input->AddCommand("nprofil", CmdProfil);

    // Helper cast pointer-to-member function ke void* untuk MSVC
    auto toVoidPtr = [](auto pmf) -> void* {
        void* p = nullptr;
        memcpy(&p, &pmf, sizeof(p));
        return p;
    };

    // Pasang hook outgoing (CInput::Send) dan incoming (CChat::AddMessage)
    void* sendAddr = toVoidPtr(&samp::CInput::Send);
    void* chatAddr = toVoidPtr(&samp::CChat::AddMessage);
    g_hookSend.Install(sendAddr, (void*)hkInputSend);
    g_hookChat.Install(chatAddr, (void*)hkChatAddMessage);

    // Tunggu D3D9 siap lalu hook Kiero
    for (int i = 0; i < 40; ++i) {
        if (kiero::init(kiero::RenderType::D3D9) == kiero::Status::Success) {
            kiero::bind(16, (void**)&oReset, hkReset);
            kiero::bind(42, (void**)&oEndScene, hkEndScene);
            break;
        }
        Sleep(250);
    }

    AddChat("JGRPTranslator V15.00 aktif! Ketik /naren untuk menu.");
    return 0;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
        CreateThread(nullptr, 0, MainThread, nullptr, 0, nullptr);
    }
    return TRUE;
}
