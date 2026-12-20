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
static std::map<std::string, CharacterProfile> g_profiles;
static bool g_showMenu = false;
static bool g_imguiInit = false;
static char g_apiKeyInput[256] = "";
static char g_accentInput[128] = "";
static char g_styleInput[256] = "";
static char g_traitsInput[256] = "";
static std::string g_iniPath = "JGRPTranslator.ini";
static std::string g_profilesPath = "JGRPTranslator_profiles.ini";

// ============================================================
// WINDOWS DPAPI PROTECTION
// ============================================================
static std::string Base64Encode(const BYTE* data, DWORD len) {
    DWORD outLen = 0;
    CryptBinaryToStringA(data, len, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &outLen);
    std::string out(outLen, '\0');
    CryptBinaryToStringA(data, len, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, &out[0], &outLen);
    out.resize(outLen ? outLen - 1 : 0);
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

// ============================================================
// CHAT & INI HELPERS
// ============================================================
static void AddChat(const std::string& msg) {
    if (auto chat = samp::RefChat()) {
        chat->AddMessage(0x00FFCCFF, ("[JGRP-TR] " + msg).c_str());
    }
}

static void SaveConfig() {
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
}

static void LoadConfig() {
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
}

// ============================================================
// PROFIL MANAGEMENT
// ============================================================
static void SaveProfile(const std::string& name) {
    CharacterProfile p{ g_cfg.accent, g_cfg.style, g_cfg.traits, g_cfg.grammar, g_cfg.actionStyle, g_cfg.descStyle };
    g_profiles[name] = p;
    WritePrivateProfileStringA(name.c_str(), "Accent", p.accent.c_str(), g_profilesPath.c_str());
    WritePrivateProfileStringA(name.c_str(), "Style", p.style.c_str(), g_profilesPath.c_str());
    WritePrivateProfileStringA(name.c_str(), "Traits", p.traits.c_str(), g_profilesPath.c_str());
    WritePrivateProfileStringA(name.c_str(), "Grammar", p.grammar.c_str(), g_profilesPath.c_str());
    WritePrivateProfileStringA(name.c_str(), "ActionStyle", p.actionStyle.c_str(), g_profilesPath.c_str());
    WritePrivateProfileStringA(name.c_str(), "DescriptionStyle", p.descStyle.c_str(), g_profilesPath.c_str());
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
    SaveConfig();
    return true;
}

static void DeleteProfile(const std::string& name) {
    WritePrivateProfileStringA(name.c_str(), nullptr, nullptr, g_profilesPath.c_str());
    g_profiles.erase(name);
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
        "[INFO]", "[ERROR]", "[SERVER]", "[CMD]", "[WARN]",
        "SERVER:", "USAGE:", "AdmCmd:", "((", "* You ", "Info:"
    };
    for (const auto& prefix : skipPrefixes) {
        if (text.rfind(prefix, 0) == 0) return true;
    }
    return false;
}

static std::string ProtectEntities(const std::string& input, std::vector<std::string>& saved) {
    // Lindungi Mask_XXXXXX, ID angka, nomor telepon, dan angka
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
// PROMPT BUILDER & WINHTTP REQUEST
// ============================================================
static std::string BuildSystemPrompt(const std::string& cmdType) {
    std::ostringstream ss;
    ss << "Translate GTA SA-MP roleplay chat accurately while preserving __ENTx__ tokens, player names, vehicles, locations, and numbers. ";
    ss << "Grammar mode: " << g_cfg.grammar << ". ";
    if (cmdType == "/me") ss << "Action style: " << g_cfg.actionStyle << ". ";
    if (cmdType == "/do") ss << "Description style: " << g_cfg.descStyle << ". ";
    if (!g_cfg.accent.empty()) ss << "Use single accent: " << g_cfg.accent << ". ";
    if (!g_cfg.style.empty()) ss << "Speaking style: " << g_cfg.style << ". ";
    if (!g_cfg.traits.empty()) ss << "Character traits: " << g_cfg.traits << ". ";
    ss << "Return ONLY the translated text.";
    return ss.str();
}

static std::string WinHttpPost(const std::wstring& host, const std::wstring& path,
                               const std::string& body, const std::wstring& headers) {
    HINTERNET hSession = WinHttpOpen(L"JGRPTranslator/15.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, nullptr, nullptr, 0);
    if (!hSession) return "";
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

// ============================================================
// SA-MP COMMAND HANDLERS
// ============================================================
static void __cdecl CmdNaren(const char*) {
    g_showMenu = !g_showMenu;
    if (auto game = samp::RefGame()) {
        game->SetCursorMode(g_showMenu ? samp::CURSOR_LOCKCAM : samp::CURSOR_NONE, !g_showMenu);
    }
}

static void __cdecl CmdGrammar(const char* params) {
    std::string arg = params ? params : "";
    if (arg == "off" || arg == "basic" || arg == "rp") {
        g_cfg.grammar = arg;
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
        SaveConfig();
        AddChat("Aksen direset.");
    } else if (!arg.empty()) {
        g_cfg.accent = arg;
        SaveConfig();
        AddChat("Aksen diatur ke: " + arg);
    } else {
        AddChat("Penggunaan: /ubah [Aksen] atau /ubah reset");
    }
}

static void __cdecl CmdGaya(const char* params) {
    std::string arg = params ? params : "";
    g_cfg.style = arg;
    SaveConfig();
    AddChat("Gaya bicara diatur ke: " + (arg.empty() ? "(kosong)" : arg));
}

static void __cdecl CmdSifat(const char* params) {
    std::string arg = params ? params : "";
    g_cfg.traits = arg;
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
// IMGUI D3D9 HOOK (/naren)
// ============================================================
typedef HRESULT(__stdcall* EndSceneFn)(LPDIRECT3DDEVICE9);
static EndSceneFn oEndScene = nullptr;

static HRESULT __stdcall hkEndScene(LPDIRECT3DDEVICE9 pDevice) {
    if (!g_imguiInit) {
        D3DDEVICE_CREATION_PARAMETERS cp{};
        pDevice->GetCreationParameters(&cp);
        ImGui::CreateContext();
        ImGui_ImplWin32_Init(cp.hFocusWindow);
        ImGui_ImplDX9_Init(pDevice);
        strcpy_s(g_accentInput, g_cfg.accent.c_str());
        strcpy_s(g_styleInput, g_cfg.style.c_str());
        strcpy_s(g_traitsInput, g_cfg.traits.c_str());
        g_imguiInit = true;
    }

    if (g_showMenu) {
        ImGui_ImplDX9_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

        ImGui::SetNextWindowSize(ImVec2(430, 390), ImGuiCond_FirstUseEver);
        if (ImGui::Begin("JGRP Translator V15.00 (/naren)", &g_showMenu)) {
            ImGui::Checkbox("Aktifkan Translator", &g_cfg.enabled);

            const char* providers[] = { "gemini", "groq", "openai", "cloudflare", "mistral" };
            static int curProv = 0;
            if (ImGui::Combo("Provider", &curProv, providers, 5)) g_cfg.provider = providers[curProv];

            const char* modes[] = { "outgoing", "incoming", "both" };
            static int curMode = 2;
            if (ImGui::Combo("Mode", &curMode, modes, 3)) g_cfg.mode = modes[curMode];

            const char* grammars[] = { "off", "basic", "rp" };
            static int curGram = 2;
            if (ImGui::Combo("Grammar", &curGram, grammars, 3)) g_cfg.grammar = grammars[curGram];

            ImGui::Separator();
            ImGui::InputText("Aksen", g_accentInput, sizeof(g_accentInput));
            ImGui::InputText("Gaya Bicara", g_styleInput, sizeof(g_styleInput));
            ImGui::InputText("Sifat", g_traitsInput, sizeof(g_traitsInput));
            ImGui::InputText("API Key (DPAPI)", g_apiKeyInput, sizeof(g_apiKeyInput), ImGuiInputTextFlags_Password);

            if (ImGui::Button("Simpan Pengaturan")) {
                g_cfg.accent = g_accentInput;
                g_cfg.style = g_styleInput;
                g_cfg.traits = g_traitsInput;
                if (g_apiKeyInput[0] != '\0') g_cfg.apiKey = g_apiKeyInput;
                SaveConfig();
                AddChat("Pengaturan disimpan ke JGRPTranslator.ini");
            }
        }
        ImGui::End();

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

    if (kiero::init(kiero::RenderType::D3D9) == kiero::Status::Success) {
        kiero::bind(42, (void**)&oEndScene, hkEndScene);
    }

    AddChat("JGRPTranslator V15.00 siap. Ketik /naren untuk membuka menu.");
    return 0;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
        CreateThread(nullptr, 0, MainThread, nullptr, 0, nullptr);
    }
    return TRUE;
}
