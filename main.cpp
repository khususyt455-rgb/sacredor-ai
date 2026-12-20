#include <windows.h>
#include <winhttp.h>
#include <string>
#include <sstream>
#include <vector>
#include <thread>
#include <atomic>
#include <algorithm>
#include "MinHook.h"
#include "imgui.h"
#include "imgui_impl_dx9.h"
#include "imgui_impl_win32.h"

#pragma comment(lib, "winhttp.lib")

// ==========================================
// OFFSETS SA-MP 0.3.DL-R1
// ==========================================
constexpr DWORD SAMP_SENDCHAT_OFFSET   = 0x5820;   // CGame/CInput SendChat
constexpr DWORD SAMP_SENDCMD_OFFSET    = 0x69190;  // CInput::Send
constexpr DWORD SAMP_ADDCHATMSG_OFFSET = 0x67650;  // CChat::AddMessage
constexpr DWORD SAMP_CHAT_PTR_OFFSET   = 0x2ACA10; // CChat*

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

std::atomic<bool> g_MenuOpen(false);
std::atomic<TranslateStyle> g_CurrentStyle(TranslateStyle::OFF);

// Masukkan API Key Groq kamu di sini (atau baca dari .ini)
std::string g_ApiKey = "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";
DWORD g_SampBase = 0;

// Typedef fungsi SA-MP
typedef void(__thiscall* tSendChat)(void* thisPtr, const char* szText);
typedef void(__thiscall* tSendCmd)(void* thisPtr, const char* szCmd);
typedef void(__thiscall* tAddChatMsg)(void* thisPtr, DWORD color, const char* szText);

tSendChat oSendChat = nullptr;
tSendCmd  oSendCmd  = nullptr;

// Helper menampilkan pesan lokal di chatbox
void AddClientMessage(DWORD color, const char* text) {
    if (!g_SampBase) return;
    DWORD pChat = *(DWORD*)(g_SampBase + SAMP_CHAT_PTR_OFFSET);
    if (pChat) {
        auto fn = (tAddChatMsg)(g_SampBase + SAMP_ADDCHATMSG_OFFSET);
        fn((void*)pChat, color, text);
    }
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
        case TranslateStyle::GANGSTER: return "Translate to natural English using South Central/Los Santos street gangster slang (e.g., homie, dawg, aint, finna). Return ONLY the translated text without quotes.";
        case TranslateStyle::FORMAL:   return "Translate to polite, professional, formal English. Return ONLY the translated text without quotes.";
        case TranslateStyle::BIKER:    return "Translate to rugged English using motorcycle club/biker slang (e.g., brother, prospect, iron, road). Return ONLY the translated text without quotes.";
        case TranslateStyle::FACTION:  return "Translate to clear, disciplined tactical/official English suitable for LEO/Faction roleplay. Return ONLY the translated text without quotes.";
        default:                       return "Translate to natural English. Return ONLY the translated text without quotes.";
    }
}

// ==========================================
// JSON HELPERS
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
            default:   o << c;      break;
        }
    }
    return o.str();
}

// Parser ringan untuk mengambil field "content" dari respons Groq
std::string ExtractJsonContent(const std::string& json) {
    size_t pos = json.find("\"content\"");
    if (pos == std::string::npos) return "";
    pos = json.find(':', pos + 9);
    if (pos == std::string::npos) return "";
    pos = json.find('"', pos + 1);
    if (pos == std::string::npos) return "";
    pos++;

    std::string out;
    bool escaped = false;
    for (size_t i = pos; i < json.size(); ++i) {
        char c = json[i];
        if (escaped) {
            if (c == 'n') out.push_back(' ');
            else if (c == 'r') {}
            else if (c == 't') out.push_back(' ');
            else out.push_back(c);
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

// ==========================================
// TRANSLATE FUNCTION (GROQ API VIA WINHTTP)
// ==========================================
std::string TranslateText(const std::string& input, TranslateStyle style) {
    if (style == TranslateStyle::OFF || input.empty()) return input;
    if (g_ApiKey.find("MASUKKAN_API_KEY") != std::string::npos) {
        return "[EN-" + GetStyleName(style) + "] " + input;
    }

    HINTERNET hSession = WinHttpOpen(L"SAMPTranslate/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) return input;

    HINTERNET hConnect = WinHttpConnect(hSession, L"api.groq.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!hConnect) { WinHttpCloseHandle(hSession); return input; }

    HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"POST", L"/openai/v1/chat/completions", NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!hRequest) { WinHttpCloseHandle(hConnect); WinHttpCloseHandle(hSession); return input; }

    std::string body = R"({"model":"llama-3.1-8b-instant","messages":[{"role":"system","content":")" +
        EscapeJson(GetStylePrompt(style)) +
        R"("},{"role":"user","content":")" +
        EscapeJson(input) + R"("}],"temperature":0.7})";

    std::wstring headers = L"Content-Type: application/json\r\nAuthorization: Bearer " +
        std::wstring(g_ApiKey.begin(), g_ApiKey.end()) + L"\r\n";

    BOOL bResults = WinHttpSendRequest(hRequest, headers.c_str(), -1, (LPVOID)body.c_str(), (DWORD)body.size(), (DWORD)body.size(), 0);
    std::string response;

    if (bResults && WinHttpReceiveResponse(hRequest, NULL)) {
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
    }

    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);

    std::string translated = ExtractJsonContent(response);
    return translated.empty() ? input : translated;
}

// ==========================================
// HOOKS: SENDCHAT & SENDCOMMAND
// ==========================================
void __fastcall Hook_SendChat(void* thisPtr, void* edx, const char* szText) {
    if (!szText || strlen(szText) == 0) {
        oSendChat(thisPtr, szText);
        return;
    }

    TranslateStyle style = g_CurrentStyle.load();
    if (style != TranslateStyle::OFF) {
        std::string orig(szText);
        std::thread([thisPtr, orig, style]() {
            std::string translated = TranslateText(orig, style);
            oSendChat(thisPtr, translated.c_str());
        }).detach();
        return;
    }

    oSendChat(thisPtr, szText);
}

void __fastcall Hook_SendCmd(void* thisPtr, void* edx, const char* szCmd) {
    if (!szCmd) {
        oSendCmd(thisPtr, szCmd);
        return;
    }

    std::string cmdStr(szCmd);
    std::string lowerCmd = cmdStr;
    std::transform(lowerCmd.begin(), lowerCmd.end(), lowerCmd.begin(), ::tolower);

    // Command: /tmenu
    if (lowerCmd == "/tmenu") {
        g_MenuOpen.store(!g_MenuOpen.load());
        return;
    }

    // Command: /atranslate [mode]
    if (lowerCmd.rfind("/atranslate", 0) == 0) {
        std::string arg = "";
        if (lowerCmd.size() > 12) arg = lowerCmd.substr(12);

        if (arg == "off") {
            g_CurrentStyle.store(TranslateStyle::OFF);
            AddClientMessage(0xFFAA00FF, "[ATranslate] Auto translate dimatikan.");
        } else if (arg == "gangster") {
            g_CurrentStyle.store(TranslateStyle::GANGSTER);
            AddClientMessage(0x00FF00FF, "[ATranslate] Mode aktif: Gangster");
        } else if (arg == "formal") {
            g_CurrentStyle.store(TranslateStyle::FORMAL);
            AddClientMessage(0x00FF00FF, "[ATranslate] Mode aktif: Formal");
        } else if (arg == "biker") {
            g_CurrentStyle.store(TranslateStyle::BIKER);
            AddClientMessage(0x00FF00FF, "[ATranslate] Mode aktif: Biker");
        } else if (arg == "faction") {
            g_CurrentStyle.store(TranslateStyle::FACTION);
            AddClientMessage(0x00FF00FF, "[ATranslate] Mode aktif: Faction");
        } else {
            AddClientMessage(0xFFFFFFFF, "Gunakan: /atranslate [gangster/formal/biker/faction/off]");
        }
        return;
    }

    // Intercept /me dan /do jika translate aktif
    TranslateStyle style = g_CurrentStyle.load();
    if (style != TranslateStyle::OFF && (lowerCmd.rfind("/me ", 0) == 0 || lowerCmd.rfind("/do ", 0) == 0)) {
        std::string prefix = cmdStr.substr(0, 4);
        std::string message = cmdStr.substr(4);

        std::thread([thisPtr, prefix, message, style]() {
            std::string translated = TranslateText(message, style);
            std::string fullCmd = prefix + translated;
            oSendCmd(thisPtr, fullCmd.c_str());
        }).detach();
        return;
    }

    oSendCmd(thisPtr, szCmd);
}

// ==========================================
// RENDER IMGUI MENU (/tmenu)
// ==========================================
void RenderTranslateMenu() {
    if (!g_MenuOpen.load()) return;

    bool open = true;
    ImGui::SetNextWindowSize(ImVec2(320, 230), ImGuiCond_FirstUseEver);
    if (ImGui::Begin("Auto-Translate Menu (/tmenu)", &open, ImGuiWindowFlags_NoCollapse)) {
        TranslateStyle cur = g_CurrentStyle.load();
        ImGui::Text("Status saat ini: %s", GetStyleName(cur).c_str());
        ImGui::Separator();

        if (ImGui::Button("OFF", ImVec2(-1, 25)))      g_CurrentStyle.store(TranslateStyle::OFF);
        if (ImGui::Button("Gangster", ImVec2(-1, 25))) g_CurrentStyle.store(TranslateStyle::GANGSTER);
        if (ImGui::Button("Formal", ImVec2(-1, 25)))   g_CurrentStyle.store(TranslateStyle::FORMAL);
        if (ImGui::Button("Biker", ImVec2(-1, 25)))    g_CurrentStyle.store(TranslateStyle::BIKER);
        if (ImGui::Button("Faction", ImVec2(-1, 25)))  g_CurrentStyle.store(TranslateStyle::FACTION);

        ImGui::Separator();
        ImGui::TextWrapped("Berlaku untuk: Chat biasa, /me, dan /do.");
    }
    ImGui::End();

    if (!open) g_MenuOpen.store(false);
}

// ==========================================
// INITIALIZATION THREAD
// ==========================================
void MainThread(HMODULE hModule) {
    while ((g_SampBase = (DWORD)GetModuleHandleA("samp.dll")) == 0) {
        Sleep(200);
    }
    Sleep(3000);

    MH_Initialize();

    void* pSendChat = (void*)(g_SampBase + SAMP_SENDCHAT_OFFSET);
    void* pSendCmd  = (void*)(g_SampBase + SAMP_SENDCMD_OFFSET);

    MH_CreateHook(pSendChat, &Hook_SendChat, reinterpret_cast<LPVOID*>(&oSendChat));
    MH_CreateHook(pSendCmd,  &Hook_SendCmd,  reinterpret_cast<LPVOID*>(&oSendCmd));

    MH_EnableHook(MH_ALL_HOOKS);
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved) {
    if (ul_reason_for_call == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
        CreateThread(nullptr, 0, (LPTHREAD_START_ROUTINE)MainThread, hModule, 0, nullptr);
    } else if (ul_reason_for_call == DLL_PROCESS_DETACH) {
        MH_DisableHook(MH_ALL_HOOKS);
        MH_Uninitialize();
    }
    return TRUE;
}
