#define NOMINMAX
#include <windows.h>
#include <d3d9.h>
#include <string>
#include <vector>
#include <thread>
#include <chrono>
#include <fstream>
#include <sstream>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <iomanip>
#include <cstring>

#include "imgui/imgui.h"
#include "imgui/backends/imgui_impl_dx9.h"
#include "imgui/backends/imgui_impl_win32.h"
#include "sampapi/0.3.DL-1/CChat.h"
#include "sampapi/0.3.DL-1/CInput.h"
#include "sampapi/0.3.DL-1/CGame.h"

extern LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

typedef long(__stdcall* EndScene_t)(LPDIRECT3DDEVICE9);
typedef long(__stdcall* Reset_t)(LPDIRECT3DDEVICE9, D3DPRESENT_PARAMETERS*);
typedef LRESULT(CALLBACK* WNDPROC)(HWND, UINT, WPARAM, LPARAM);

static EndScene_t oEndScene = nullptr;
static Reset_t oReset = nullptr;
static WNDPROC oWndProc = nullptr;
static void** pVTable = nullptr;
static HWND window = nullptr;
static bool init = false;

// State UI
static bool showGUI = false;
static bool lastShowGUI = false;
static int currentTab = 0;

// Kalkulator
static char kalkulatorInput[512] = "";
static std::string kalkulatorHasil = "";

// Penghasilan
static char penghasilanInput[128] = "";
static long long totalPenghasilan = 0;

// Component
static char componentInput[128] = "";
static long long totalComponent = 0;

// RGB UI
static int uiColorR = 255;
static int uiColorG = 200;
static int uiColorB = 80;

// Save File Path (disimpan sejajar dengan file .asi / folder GTA SA)
static std::string saveFile = "mechanic_save.txt";
static bool isProcessingDo = false;
static bool isSendingChat = false;

// =========================
// HELPER FUNCTIONS
// =========================
ImVec4 rgb(int r, int g, int b, int a = 255) {
    return ImVec4(r / 255.0f, g / 255.0f, b / 255.0f, a / 255.0f);
}

void SendCommand(const std::string& text) {
    if (text.empty()) return;

    auto input = sampapi::v03dl::RefInputBox();
    if (!input) return;

    if (text[0] == '/') {
        input->Send(text.c_str());
        return;
    }

    if (isSendingChat) return;
    isSendingChat = true;

    if (OpenClipboard(nullptr)) {
        EmptyClipboard();
        HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, text.size() + 1);
        if (hMem) {
            void* pMem = GlobalLock(hMem);
            if (pMem) {
                memcpy(pMem, text.c_str(), text.size() + 1);
                GlobalUnlock(hMem);
                if (!SetClipboardData(CF_TEXT, hMem)) {
                    GlobalFree(hMem);
                }
            } else {
                GlobalFree(hMem);
            }
        }
        CloseClipboard();
    }

    std::thread([]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));

        // Tekan 'T' untuk buka chat
        keybd_event('T', 0, 0, 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        keybd_event('T', 0, KEYEVENTF_KEYUP, 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(60));

        // Ctrl+V
        keybd_event(VK_CONTROL, 0, 0, 0);
        keybd_event('V', 0, 0, 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        keybd_event('V', 0, KEYEVENTF_KEYUP, 0);
        keybd_event(VK_CONTROL, 0, KEYEVENTF_KEYUP, 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(40));

        // Enter
        keybd_event(VK_RETURN, 0, 0, 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        keybd_event(VK_RETURN, 0, KEYEVENTF_KEYUP, 0);

        isSendingChat = false;
    }).detach();
}

void SendWelcomeMSG() {
    SendCommand("Selamat datang di Midnight Street Garage! Ada yang bisa kami bantu untuk kendaraan anda?");
}

void SendThanksMSG() {
    SendCommand("Terima kasih telah mempercayakan kendaraan anda di Midnight Street Garage. Hati-hati di jalan!");
}

void AddChatMsg(const std::string& text, DWORD color = 0xFFFFD700) {
    auto chat = sampapi::v03dl::RefChat();
    if (chat) {
        chat->AddMessage(color, text.c_str());
    }
}

std::string FormatNumber(double val) {
    if (std::floor(val) == val) {
        return std::to_string(static_cast<long long>(val));
    }
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(2) << val;
    std::string s = oss.str();
    s.erase(s.find_last_not_of('0') + 1, std::string::npos);
    if (!s.empty() && s.back() == '.') s.pop_back();
    return s;
}

// =========================
// SIMPLE MATH EVALUATOR
// (Pengganti load("return " .. expr) di Lua)
// =========================
class ExprParser {
    const char* s;
    void skipSpaces() { while (*s && std::isspace(static_cast<unsigned char>(*s))) ++s; }

    double parseNumber() {
        skipSpaces();
        char* end = nullptr;
        double val = std::strtod(s, &end);
        if (end == s) throw std::runtime_error("Invalid number");
        s = end;
        return val;
    }

    double parseFactor() {
        skipSpaces();
        if (*s == '(') {
            ++s;
            double val = parseExpr();
            skipSpaces();
            if (*s != ')') throw std::runtime_error("Missing )");
            ++s;
            return val;
        }
        if (*s == '+') { ++s; return parseFactor(); }
        if (*s == '-') { ++s; return -parseFactor(); }
        return parseNumber();
    }

    double parseTerm() {
        double val = parseFactor();
        while (true) {
            skipSpaces();
            if (*s == '*') { ++s; val *= parseFactor(); }
            else if (*s == '/') {
                ++s;
                double d = parseFactor();
                if (d == 0.0) throw std::runtime_error("Div by zero");
                val /= d;
            } else break;
        }
        return val;
    }

    double parseExpr() {
        double val = parseTerm();
        while (true) {
            skipSpaces();
            if (*s == '+') { ++s; val += parseTerm(); }
            else if (*s == '-') { ++s; val -= parseTerm(); }
            else break;
        }
        return val;
    }

public:
    double eval(const std::string& expr) {
        s = expr.c_str();
        double val = parseExpr();
        skipSpaces();
        if (*s != '\0') throw std::runtime_error("Unexpected char");
        return val;
    }
};

// =========================
// SAVE / LOAD DATA
// =========================
void SaveData() {
    std::ofstream file(saveFile, std::ios::trunc);
    if (file.is_open()) {
        file << totalPenghasilan << "\n";
        file << totalComponent << "\n";
        file << uiColorR << "\n";
        file << uiColorG << "\n";
        file << uiColorB;
        file.close();
    }
}

void LoadData() {
    std::ifstream file(saveFile);
    if (file.is_open()) {
        long long income = 0, comp = 0;
        int r = 255, g = 200, b = 80;
        if (file >> income >> comp >> r >> g >> b) {
            totalPenghasilan = income;
            totalComponent = comp;
            uiColorR = std::clamp(r, 0, 255);
            uiColorG = std::clamp(g, 0, 255);
            uiColorB = std::clamp(b, 0, 255);
        }
        file.close();
    } else {
        totalPenghasilan = 0;
        totalComponent = 0;
        uiColorR = 255;
        uiColorG = 200;
        uiColorB = 80;
        SaveData();
    }
}

// =========================
// STYLE
// =========================
void ApplyStyle() {
    ImGuiStyle& style = ImGui::GetStyle();

    style.WindowPadding  = ImVec2(10, 10);
    style.FramePadding   = ImVec2(6, 5);
    style.ItemSpacing    = ImVec2(6, 6);
    style.WindowRounding = 10.0f;
    style.FrameRounding  = 6.0f;
    style.ScrollbarSize  = 10.0f;
    style.GrabRounding   = 6.0f;

    style.Colors[ImGuiCol_WindowBg]         = rgb(20, 20, 25, 240);
    style.Colors[ImGuiCol_Border]           = rgb(uiColorR, uiColorG, uiColorB);
    style.Colors[ImGuiCol_BorderShadow]     = rgb(0, 0, 0, 180);
    style.Colors[ImGuiCol_Text]             = rgb(255, 225, 150);

    style.Colors[ImGuiCol_TitleBg]          = rgb(25, 20, 15);
    style.Colors[ImGuiCol_TitleBgActive]    = rgb(35, 25, 20);
    style.Colors[ImGuiCol_TitleBgCollapsed] = rgb(25, 20, 15);

    style.Colors[ImGuiCol_Button] = rgb(
        std::max(uiColorR - 60, 0),
        std::max(uiColorG - 60, 0),
        std::max(uiColorB - 60, 0),
        255
    );
    style.Colors[ImGuiCol_ButtonHovered] = rgb(uiColorR, uiColorG, uiColorB, 255);
    style.Colors[ImGuiCol_ButtonActive]  = rgb(
        std::min(uiColorR + 30, 255),
        std::min(uiColorG + 30, 255),
        std::min(uiColorB + 30, 255),
        255
    );
}

// =========================
// COMMAND HANDLER
// =========================
void __cdecl CmdLmeka(const char* params) {
    showGUI = !showGUI;
}

// =========================
// WNDPROC HOOK
// =========================
LRESULT __stdcall WndProc(const HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
    // Hotkey F2 dan F3 (jalan kapan saja selama tidak sedang mengetik di chat/input)
    if (uMsg == WM_KEYDOWN && !(lParam & 0x40000000)) {
        auto input = sampapi::v03dl::RefInputBox();
        bool chatOpen = (input && input->m_bEnabled);
        bool imguiTyping = (init && showGUI && ImGui::GetIO().WantTextInput);

        if (!chatOpen && !imguiTyping) {
            if (wParam == VK_F2) {
                SendWelcomeMSG();
                return TRUE;
            }
            if (wParam == VK_F3) {
                SendThanksMSG();
                return TRUE;
            }
        }
    }

    if (showGUI) {
        if (uMsg == WM_SETCURSOR) {
            SetCursor(nullptr);
            return TRUE;
        }

        ImGui_ImplWin32_WndProcHandler(hWnd, uMsg, wParam, lParam);

        ImGuiIO& io = ImGui::GetIO();
        if (io.WantCaptureMouse &&
            (uMsg == WM_LBUTTONDOWN || uMsg == WM_LBUTTONUP ||
             uMsg == WM_RBUTTONDOWN || uMsg == WM_RBUTTONUP ||
             uMsg == WM_MOUSEWHEEL || uMsg == WM_MOUSEMOVE)) {
            return true;
        }
        if (io.WantTextInput &&
            (uMsg == WM_KEYDOWN || uMsg == WM_KEYUP || uMsg == WM_CHAR)) {
            return true;
        }
    }
    return CallWindowProc(oWndProc, hWnd, uMsg, wParam, lParam);
}

// =========================
// D3D9 HOOKS
// =========================
long __stdcall hkReset(LPDIRECT3DDEVICE9 pDevice, D3DPRESENT_PARAMETERS* pPresentationParameters) {
    if (init) {
        ImGui_ImplDX9_InvalidateDeviceObjects();
    }
    long result = oReset(pDevice, pPresentationParameters);
    if (init && result >= 0) {
        ImGui_ImplDX9_CreateDeviceObjects();
    }
    return result;
}

long __stdcall hkEndScene(LPDIRECT3DDEVICE9 pDevice) {
    if (!init) {
        D3DDEVICE_CREATION_PARAMETERS params;
        pDevice->GetCreationParameters(&params);
        window = params.hFocusWindow;

        ImGui::CreateContext();
        ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
        ImGui_ImplWin32_Init(window);
        ImGui_ImplDX9_Init(pDevice);
        oWndProc = (WNDPROC)SetWindowLongPtr(window, GWL_WNDPROC, (LONG_PTR)WndProc);

        init = true;
    }

    ImGuiIO& io = ImGui::GetIO();
    io.MouseDrawCursor = false;

    auto game = sampapi::v03dl::RefGame();
    if (showGUI) {
        if (game && game->m_nCursorMode != 2) {
            game->SetCursorMode(2, 0);
        }
        if (!io.WantTextInput) {
            *(BYTE*)0xB73458 = 0; // Buka kunci kontrol agar WASD tetap jalan
        }
    } else if (lastShowGUI && !showGUI) {
        if (game) {
            game->SetCursorMode(0, 1);
        }
    }
    lastShowGUI = showGUI;

    if (showGUI) {
        ImGui_ImplDX9_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

        ApplyStyle();

        ImGui::SetNextWindowSize(ImVec2(620, 620), ImGuiCond_FirstUseEver);
        ImGui::SetNextWindowPos(ImVec2(350, 120), ImGuiCond_FirstUseEver);

        ImGui::Begin("Vanthesmitch Rp Meka", &showGUI);

        // Tab Buttons
        if (ImGui::Button("[Petunjuk]", ImVec2(80, 30))) currentTab = 0;
        ImGui::SameLine();
        if (ImGui::Button("[Meka]", ImVec2(65, 30))) currentTab = 1;
        ImGui::SameLine();
        if (ImGui::Button("[Income]", ImVec2(70, 30))) currentTab = 2;
        ImGui::SameLine();
        if (ImGui::Button("[Component]", ImVec2(90, 30))) currentTab = 7;
        ImGui::SameLine();
        if (ImGui::Button("[Calc]", ImVec2(60, 30))) currentTab = 3;
        ImGui::SameLine();
        if (ImGui::Button("[Price]", ImVec2(65, 30))) currentTab = 4;
        ImGui::SameLine();
        if (ImGui::Button("[RGB]", ImVec2(55, 30))) currentTab = 5;
        ImGui::SameLine();
        if (ImGui::Button("[Credit]", ImVec2(65, 30))) currentTab = 6;

        ImGui::Separator();
        ImGui::Spacing();

        ImVec4 accent = rgb(uiColorR, uiColorG, uiColorB);

        // =========================
        // TAB 0: PETUNJUK
        // =========================
        if (currentTab == 0) {
            ImGui::BeginChild("##petunjuk", ImVec2(0, 500), true);
            ImGui::TextColored(accent, "PETUNJUK PENGGUNAAN");
            ImGui::Separator();
            ImGui::Spacing();

            ImGui::Text("• [F2] Salam Selamat Datang (Midnight Street Garage)");
            ImGui::Text("• [F3] Ucapan Terima Kasih");
            ImGui::Spacing();

            ImGui::Text("• [Meka]");
            ImGui::Text("Roleplay mekanik dan modifikasi kendaraan.");
            ImGui::Spacing();

            ImGui::Text("• [Income]");
            ImGui::Text("Menghitung total penghasilan mekanik.");
            ImGui::Spacing();

            ImGui::Text("• [Component]");
            ImGui::Text("Menghitung total component yang dipakai.");
            ImGui::Text("Tersimpan otomatis.");
            ImGui::Spacing();

            ImGui::Text("• [Calc]");
            ImGui::Text("Kalkulator + Bill otomatis.");
            ImGui::Spacing();

            ImGui::Text("• [Price]");
            ImGui::Text("Daftar harga modifikasi.");
            ImGui::Spacing();

            ImGui::Text("• [RGB]");
            ImGui::Text("Mengubah warna GUI dan tombol.");
            ImGui::Spacing();

            ImGui::Text("• [Credit]");
            ImGui::Text("Informasi pembuat script.");
            ImGui::Spacing();

            ImGui::TextColored(accent, "Gunakan /lmeka untuk membuka GUI.");
            ImGui::EndChild();
        }

        // =========================
        // TAB 1: MEKA
        // =========================
        if (currentTab == 1) {
            if (ImGui::Button("Salam Datang [F2]", ImVec2(250, 32))) SendWelcomeMSG();
            ImGui::SameLine();
            if (ImGui::Button("Terima Kasih [F3]", ImVec2(250, 32))) SendThanksMSG();

            ImGui::Separator();

            if (ImGui::Button("Service", ImVec2(250, 32))) SendCommand("/service");
            ImGui::SameLine();
            if (ImGui::Button("Hood", ImVec2(250, 32))) SendCommand("/hood");

            if (ImGui::Button("Periksa", ImVec2(170, 32))) {
                SendCommand("/me memeriksa kondisi kendaraan di depan dengan bantuan alat mekanik dan kedua tangan");
            }
            ImGui::SameLine();
            if (ImGui::Button("Do proses", ImVec2(170, 32))) {
                if (!isProcessingDo) {
                    isProcessingDo = true;
                    std::thread([]() {
                        SendCommand("/do Proses");
                        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
                        SendCommand("/do 1>>>5");
                        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
                        SendCommand("/do 2>>>5");
                        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
                        SendCommand("/do 3>>>5");
                        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
                        SendCommand("/do 4>>>5");
                        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
                        SendCommand("/do 5>>>5");
                        isProcessingDo = false;
                    }).detach();
                }
            }
            ImGui::SameLine();
            if (ImGui::Button("Do selesai", ImVec2(170, 32))) {
                SendCommand("/do Pengerjaan Selesai dengan sukses");
            }

            ImGui::Separator();

            if (ImGui::Button("Engine", ImVec2(170, 32))) {
                SendCommand("/me memperbaiki engine kendaraan di depan dengan bantuan alat mekanik dan kedua tangan");
            }
            ImGui::SameLine();
            if (ImGui::Button("Body", ImVec2(170, 32))) {
                SendCommand("/me memperbaiki body kendaraan di depan dengan bantuan alat mekanik dan kedua tangan");
            }
            ImGui::SameLine();
            if (ImGui::Button("Tires", ImVec2(170, 32))) {
                SendCommand("/me memperbaiki tires kendaraan di depan dengan bantuan alat mekanik dan kedua tangan");
            }

            ImGui::Separator();

            if (ImGui::Button("Spray", ImVec2(125, 32))) {
                SendCommand("/me mengganti warna kendaraan dengan warna yang baru menggunakan spray mekanik dan kedua tangan");
            }
            ImGui::SameLine();
            if (ImGui::Button("Paint Job", ImVec2(125, 32))) {
                SendCommand("/me memasang stiker pada kendaraan di depan menggunakan alat mekanik dan kedua tangan");
            }
            ImGui::SameLine();
            if (ImGui::Button("Velg", ImVec2(125, 32))) {
                SendCommand("/me memasang velg baru pada kendaraan menggunakan alat mekanik dan kedua tangan");
            }
            ImGui::SameLine();
            if (ImGui::Button("Spoiler", ImVec2(125, 32))) {
                SendCommand("/me memasang spoiler pada kendaraan di depan menggunakan alat mekanik dan kedua tangan");
            }

            if (ImGui::Button("Vents", ImVec2(125, 32))) {
                SendCommand("/me memasang vents pada kendaraan di depan menggunakan alat mekanik dan kedua tangan");
            }
            ImGui::SameLine();
            if (ImGui::Button("Lights", ImVec2(125, 32))) {
                SendCommand("/me memasang lampu kendaraan menggunakan alat mekanik dan kedua tangan");
            }
            ImGui::SameLine();
            if (ImGui::Button("Exhaust", ImVec2(125, 32))) {
                SendCommand("/me memasang exhaust pada kendaraan menggunakan alat mekanik dan kedua tangan");
            }
            ImGui::SameLine();
            if (ImGui::Button("Roof", ImVec2(125, 32))) {
                SendCommand("/me memasang roof kendaraan menggunakan alat mekanik dan kedua tangan");
            }

            if (ImGui::Button("Bumper Depan", ImVec2(250, 32))) {
                SendCommand("/me memasang bumper depan pada kendaraan menggunakan alat mekanik dan kedua tangan");
            }
            ImGui::SameLine();
            if (ImGui::Button("Bumper Belakang", ImVec2(250, 32))) {
                SendCommand("/me memasang bumper belakang pada kendaraan menggunakan alat mekanik dan kedua tangan");
            }

            if (ImGui::Button("Side Skirts", ImVec2(170, 32))) {
                SendCommand("/me memasang side skirts pada kendaraan menggunakan alat mekanik dan kedua tangan");
            }
            ImGui::SameLine();
            if (ImGui::Button("Bullbars", ImVec2(170, 32))) {
                SendCommand("/me memasang bullbars pada kendaraan menggunakan alat mekanik dan kedua tangan");
            }
            ImGui::SameLine();
            if (ImGui::Button("Stereo", ImVec2(170, 32))) {
                SendCommand("/me memasang stereo kendaraan menggunakan alat mekanik dan kedua tangan");
            }

            if (ImGui::Button("Neon", ImVec2(170, 32))) {
                SendCommand("/me memasang neon pada kendaraan menggunakan alat mekanik dan kedua tangan");
            }
            ImGui::SameLine();
            if (ImGui::Button("Hydraulics", ImVec2(170, 32))) {
                SendCommand("/me memasang hydraulics pada kendaraan menggunakan alat mekanik dan kedua tangan");
            }
            ImGui::SameLine();
            if (ImGui::Button("Nitro", ImVec2(170, 32))) {
                SendCommand("/me memasang nitro pada kendaraan menggunakan alat mekanik dan kedua tangan");
            }

            ImGui::Separator();

            if (ImGui::Button("Upgrade Body", ImVec2(170, 32))) {
                SendCommand("/me melakukan upgrade body kendaraan menggunakan alat mekanik dan kedua tangan");
            }
            ImGui::SameLine();
            if (ImGui::Button("Upgrade Bensin", ImVec2(170, 32))) {
                SendCommand("/me melakukan upgrade bensin kendaraan menggunakan alat mekanik dan kedua tangan");
            }
            ImGui::SameLine();
            if (ImGui::Button("Upgrade Engine", ImVec2(170, 32))) {
                SendCommand("/me melakukan upgrade engine kendaraan menggunakan alat mekanik dan kedua tangan");
            }

            if (ImGui::Button("Reset Modif", ImVec2(522, 32))) {
                SendCommand("/me mereset seluruh modifikasi kendaraan menggunakan alat mekanik dan kedua tangan");
            }
        }

        // =========================
        // TAB 2: INCOME
        // =========================
        if (currentTab == 2) {
            ImGui::Text("Penghasilan Mekanik");
            ImGui::InputText("##income", penghasilanInput, sizeof(penghasilanInput));

            if (ImGui::Button("Add", ImVec2(250, 35))) {
                try {
                    long long angka = std::stoll(penghasilanInput);
                    totalPenghasilan += angka;
                    SaveData();
                } catch (...) {}
            }
            ImGui::SameLine();
            if (ImGui::Button("Remove", ImVec2(250, 35))) {
                try {
                    long long angka = std::stoll(penghasilanInput);
                    totalPenghasilan -= angka;
                    if (totalPenghasilan < 0) totalPenghasilan = 0;
                    SaveData();
                } catch (...) {}
            }

            ImGui::Separator();
            ImGui::TextColored(accent, "Total Penghasilan: $%lld", totalPenghasilan);
        }

        // =========================
        // TAB 7: COMPONENT
        // =========================
        if (currentTab == 7) {
            ImGui::Text("Penghitung Component");
            ImGui::InputText("##component", componentInput, sizeof(componentInput));

            if (ImGui::Button("Add Component", ImVec2(250, 35))) {
                try {
                    long long angka = std::stoll(componentInput);
                    totalComponent += angka;
                    SaveData();
                } catch (...) {}
            }
            ImGui::SameLine();
            if (ImGui::Button("Remove Component", ImVec2(250, 35))) {
                try {
                    long long angka = std::stoll(componentInput);
                    totalComponent -= angka;
                    if (totalComponent < 0) totalComponent = 0;
                    SaveData();
                } catch (...) {}
            }

            ImGui::Separator();
            ImGui::TextColored(accent, "Total Component: %lld", totalComponent);
        }

        // =========================
        // TAB 3: CALC
        // =========================
        if (currentTab == 3) {
            ImGui::Text("Kalkulator");
            ImGui::InputText("##calc", kalkulatorInput, sizeof(kalkulatorInput));

            if (ImGui::Button("Reset", ImVec2(170, 35))) {
                kalkulatorInput[0] = '\0';
                kalkulatorHasil.clear();
            }
            ImGui::SameLine();
            if (ImGui::Button("Hitung", ImVec2(170, 35))) {
                try {
                    ExprParser parser;
                    double res = parser.eval(kalkulatorInput);
                    kalkulatorHasil = FormatNumber(res);
                } catch (...) {
                    kalkulatorHasil = "Error";
                }
            }
            ImGui::SameLine();
            if (ImGui::Button("Bill", ImVec2(170, 35))) {
                if (!kalkulatorHasil.empty() && kalkulatorHasil != "Error") {
                    std::string pesan = "Baik sir/mam, total biaya kendaraan anda menjadi $" + kalkulatorHasil + ".";
                    SendCommand(pesan);
                }
            }

            ImGui::Separator();
            ImGui::Text("Hasil: %s", kalkulatorHasil.c_str());
        }

        // =========================
        // TAB 4: PRICE
        // =========================
        if (currentTab == 4) {
            ImGui::BeginChild("##pricechild", ImVec2(0, 500), true);

            ImGui::TextColored(accent, "LIST PRICE MODIFIKASI");
            ImGui::Separator();
            ImGui::Spacing();

            ImGui::Text("- Spray : $500.00");
            ImGui::Text("- Paintjob : $515.00");
            ImGui::Text("- Velg : $300.00");
            ImGui::Text("- Spoiler : $300.00");
            ImGui::Text("- Hood : $340.00");
            ImGui::Text("- Vents : $335.00");
            ImGui::Text("- Lights : $290.00");
            ImGui::Text("- Exhaust : $250.00");
            ImGui::Text("- Bumper Depan : $350.00");
            ImGui::Text("- Bumper Belakang : $350.00");
            ImGui::Text("- Roof : $350.00");
            ImGui::Text("- Side Skirts : $300.00");
            ImGui::Text("- Bullbars : $245.00");
            ImGui::Text("- Stereo : $300.00");
            ImGui::Text("- Hydraulics : $500.00");
            ImGui::Text("- Nitro 1 : $425.00");
            ImGui::Text("- Nitro 2 : $470.00");
            ImGui::Text("- Nitro 3 : $520.00");
            ImGui::Text("- Neon : $520.00");

            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();

            ImGui::TextColored(accent, "LIST PRICE UPGRADE");
            ImGui::Separator();

            ImGui::Text("- Upgrade Body : $6,000.00");
            ImGui::Text("- Upgrade Bensin : $6,000.00");
            ImGui::Text("- Upgrade Engine : $6,000.00");
            ImGui::Text("- Reset Modif : $2,700.00");

            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();

            ImGui::TextColored(accent, "RUMUS REPAIR");
            ImGui::Separator();

            ImGui::Text("Component Dipakai x Harga Component x 3");
            ImGui::Text("= Total Harga Repair");
            ImGui::Spacing();
            ImGui::Text("Contoh:");
            ImGui::Text("70 x $3 x 3 = $630");

            ImGui::EndChild();
        }

        // =========================
        // TAB 5: RGB
        // =========================
        if (currentTab == 5) {
            ImGui::Text("Red");
            if (ImGui::SliderInt("##r", &uiColorR, 0, 255)) SaveData();

            ImGui::Text("Green");
            if (ImGui::SliderInt("##g", &uiColorG, 0, 255)) SaveData();

            ImGui::Text("Blue");
            if (ImGui::SliderInt("##b", &uiColorB, 0, 255)) SaveData();

            ImGui::Separator();
            ImGui::TextColored(accent, "Preview RGB Color");
        }

        // =========================
        // TAB 6: CREDIT
        // =========================
        if (currentTab == 6) {
            ImGui::Spacing();
            ImGui::Spacing();

            ImGui::TextColored(accent, "Vanthesmitch Rp Meka");
            ImGui::Separator();

            ImGui::Text("Created By:");
            ImGui::Text("Vanthesmitch");
            ImGui::Text("&");
            ImGui::Text("Lia");

            ImGui::Spacing();
            ImGui::Text("• GUI Mechanic Roleplay");
            ImGui::Text("• Save Income System");
            ImGui::Text("• Save Component System");
            ImGui::Text("• RGB Theme");
            ImGui::Text("• Calculator + Bill");
            ImGui::Text("• Hotkey F2 (Welcome) & F3 (Thanks)");
            ImGui::Text("• ASI Plugin (SA-MP 0.3DL R1)");

            ImGui::Spacing();
            ImGui::TextColored(accent, "Thank you for using this script.");
        }

        ImGui::End();
        ImGui::EndFrame();
        ImGui::Render();
        ImGui_ImplDX9_RenderDrawData(ImGui::GetDrawData());
    }

    return oEndScene(pDevice);
}

void HookD3D9Device() {
    LPDIRECT3DDEVICE9 pDevice = nullptr;
    while (!pDevice) {
        pDevice = *reinterpret_cast<LPDIRECT3DDEVICE9*>(0xC97C28);
        Sleep(100);
    }

    pVTable = *reinterpret_cast<void***>(pDevice);
    DWORD oldProtect;

    VirtualProtect(&pVTable[16], sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProtect);
    oReset = reinterpret_cast<Reset_t>(pVTable[16]);
    pVTable[16] = reinterpret_cast<void*>(hkReset);
    VirtualProtect(&pVTable[16], sizeof(void*), oldProtect, &oldProtect);

    VirtualProtect(&pVTable[42], sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProtect);
    oEndScene = reinterpret_cast<EndScene_t>(pVTable[42]);
    pVTable[42] = reinterpret_cast<void*>(hkEndScene);
    VirtualProtect(&pVTable[42], sizeof(void*), oldProtect, &oldProtect);
}

DWORD WINAPI MainThread(LPVOID lpReserved) {
    while (sampapi::v03dl::RefInputBox() == nullptr || sampapi::v03dl::RefChat() == nullptr) {
        Sleep(100);
    }

    LoadData();
    sampapi::v03dl::RefInputBox()->AddCommand("lmeka", CmdLmeka);
    AddChatMsg("[Vanthesmitch Rp Meka] Loaded! Use /lmeka | F2 Welcome | F3 Thanks", 0xFFFFD700);

    HookD3D9Device();
    return 0;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved) {
    if (ul_reason_for_call == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);

        // Simpan mechanic_save.txt sejajar dengan lokasi file .asi
        char path[MAX_PATH] = {0};
        if (GetModuleFileNameA(hModule, path, MAX_PATH)) {
            std::string fullPath(path);
            size_t pos = fullPath.find_last_of("\\/");
            if (pos != std::string::npos) {
                saveFile = fullPath.substr(0, pos + 1) + "mechanic_save.txt";
            }
        }

        CreateThread(nullptr, 0, MainThread, hModule, 0, nullptr);
    }
    return TRUE;
}
