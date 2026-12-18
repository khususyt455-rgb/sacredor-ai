#include <windows.h>
#include <d3d9.h>
#include <string>
#include <vector>
#include <thread>
#include <chrono>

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
static bool showMenu = false;
static bool lastShowMenu = false;
static char targetID[16] = "";
static char billName[64] = "";
static int deliveryCity = 0;

// Menu quantities
static int ramen = 0, teriyaki = 0, padang = 0, samosa = 0;
static int matcha = 0, boba = 0, yuzu = 0, dimsum = 0, kakigori = 0;
static bool isSending = false;

void SendSampChat(const std::string& msg) {
    auto chat = sampapi::v03dl::RefChat();
    if (chat) {
        if (!msg.empty() && msg[0] == '/') {
            sampapi::v03dl::RefInputBox()->Send(msg.c_str());
        } else {
            chat->AddMessage(0xFFFFFFFF, msg.c_str());
        }
    }
}

std::string GenerateBillName() {
    std::vector<std::string> res;
    if (ramen > 0)    res.push_back("rmn" + std::to_string(ramen));
    if (teriyaki > 0) res.push_back("chctr" + std::to_string(teriyaki));
    if (padang > 0)   res.push_back("nspd" + std::to_string(padang));
    if (samosa > 0)   res.push_back("smsc" + std::to_string(samosa));
    if (matcha > 0)   res.push_back("mtch" + std::to_string(matcha));
    if (boba > 0)     res.push_back("boba" + std::to_string(boba));
    if (yuzu > 0)     res.push_back("yuzu" + std::to_string(yuzu));
    if (dimsum > 0)   res.push_back("dmsm" + std::to_string(dimsum));
    if (kakigori > 0) res.push_back("kkgm" + std::to_string(kakigori));

    std::string out;
    for (size_t i = 0; i < res.size(); ++i) {
        out += res[i];
        if (i + 1 < res.size()) out += ", ";
    }
    return out;
}

void ResetAll() {
    ramen = teriyaki = padang = samosa = 0;
    matcha = boba = yuzu = dimsum = kakigori = 0;
}

void SendFood(const std::string& id) {
    if (isSending || id.empty()) return;
    isSending = true;

    int qRamen = ramen, qTeriyaki = teriyaki, qPadang = padang, qSamosa = samosa;
    int qMatcha = matcha, qBoba = boba, qYuzu = yuzu, qDimsum = dimsum, qKakigori = kakigori;

    std::thread([=]() {
        auto sendItem = [&](const char* name, int qty) {
            if (qty > 0) {
                SendSampChat("/give " + id + " " + name + " " + std::to_string(qty));
                std::this_thread::sleep_for(std::chrono::milliseconds(3000));
            }
        };

        sendItem("ramen", qRamen);
        sendItem("chickenteriyaki", qTeriyaki);
        sendItem("nasipadang", qPadang);
        sendItem("samosacurry", qSamosa);
        sendItem("matchamilk", qMatcha);
        sendItem("bobatea", qBoba);
        sendItem("yuzusparkle", qYuzu);
        sendItem("dimsum", qDimsum);
        sendItem("kakigorimelon", qKakigori);

        isSending = false;
    }).detach();
}

void SendRP(const std::string& id) {
    if (id.empty()) return;
    std::thread([id]() {
        SendSampChat("/me memberikan makanan/minuman kepada orang di depan menggunakan bantuan kedua tangan");
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
        SendSampChat("/do diterima? @" + id);
    }).detach();
}

void __cdecl CmdSacredor(const char* params) {
    showMenu = !showMenu;
    SendSampChat(showMenu ? "[SacredOR] Menu DIBUKA" : "[SacredOR] Menu DITUTUP");
}

LRESULT __stdcall WndProc(const HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
    if (showMenu) {
        if (uMsg == WM_SETCURSOR) {
            SetCursor(nullptr);
            return TRUE;
        }

        ImGui_ImplWin32_WndProcHandler(hWnd, uMsg, wParam, lParam);

        ImGuiIO& io = ImGui::GetIO();
        // Hanya tahan mouse jika kursor benar-benar di atas jendela ImGui
        if (io.WantCaptureMouse &&
            (uMsg == WM_LBUTTONDOWN || uMsg == WM_LBUTTONUP ||
             uMsg == WM_RBUTTONDOWN || uMsg == WM_RBUTTONUP ||
             uMsg == WM_MOUSEWHEEL || uMsg == WM_MOUSEMOVE)) {
            return true;
        }
        // Hanya tahan keyboard saat benar-benar mengetik di kotak InputText (WantTextInput)
        // Agar WASD tetap langsung masuk ke game SA-MP untuk berjalan
        if (io.WantTextInput &&
            (uMsg == WM_KEYDOWN || uMsg == WM_KEYUP || uMsg == WM_CHAR)) {
            return true;
        }
    }
    return CallWindowProc(oWndProc, hWnd, uMsg, wParam, lParam);
}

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
    if (showMenu) {
        // Mode 3 = CURSOR_LOCKCAM: kursor SA-MP muncul tanpa kedip, kamera tidak mutar
        if (game && game->m_nCursorMode != 3) {
            game->SetCursorMode(3, 0);
        }
        // Pastikan flag kunci kontrol pemain GTA SA (CPad::DisablePlayerControls) tidak aktif
        // jika tidak sedang mengetik di kotak input ImGui
        if (!io.WantTextInput) {
            *(BYTE*)0xB73458 = 0; // Reset DisablePlayerControls (bDisablePlayerControls)
        }
    } else if (lastShowMenu && !showMenu) {
        if (game) {
            game->SetCursorMode(0, 1);
        }
    }
    lastShowMenu = showMenu;

    if (showMenu) {
        ImGui_ImplDX9_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

        ImGui::SetNextWindowSize(ImVec2(320, 480), ImGuiCond_FirstUseEver);
        ImGui::Begin("Sacred Oriental Eatery", &showMenu);

        ImGui::InputText("ID Player", targetID, sizeof(targetID));
        ImGui::InputText("Nama Bill (auto)", billName, sizeof(billName));

        ImGui::Separator();

        ImGui::RadioButton("No Delivery", &deliveryCity, 0);
        ImGui::RadioButton("LS (+1000)", &deliveryCity, 1);
        ImGui::RadioButton("LV (+1000)", &deliveryCity, 2);
        ImGui::RadioButton("SF (+500)", &deliveryCity, 3);

        ImGui::Separator();

        ImGui::InputInt("Ramen", &ramen);
        ImGui::InputInt("Teriyaki", &teriyaki);
        ImGui::InputInt("Padang", &padang);
        ImGui::InputInt("Samosa", &samosa);
        ImGui::InputInt("Matcha", &matcha);
        ImGui::InputInt("Boba", &boba);
        ImGui::InputInt("Yuzu", &yuzu);
        ImGui::InputInt("Dimsum", &dimsum);
        ImGui::InputInt("Kakigori", &kakigori);

        ImGui::Separator();

        int deliveryPrice = 0;
        if (deliveryCity == 1 || deliveryCity == 2) deliveryPrice = 1000;
        else if (deliveryCity == 3) deliveryPrice = 500;

        int total = ramen * 135 + teriyaki * 130 + padang * 125 +
                    samosa * 120 + matcha * 115 + boba * 110 +
                    yuzu * 100 + dimsum * 80 + kakigori * 75;
        int grandTotal = total + deliveryPrice;

        std::string autoBill = GenerateBillName();

        ImGui::Text("Total: $%d", grandTotal);
        ImGui::Text("Auto Bill:");
        ImGui::TextWrapped("%s", autoBill.c_str());

        ImGui::Separator();

        if (ImGui::Button("Kirim Bill")) {
            std::string nama = (strlen(billName) > 0) ? billName : autoBill;
            SendSampChat("/givebill " + std::string(targetID) + " " + std::to_string(grandTotal) + " " + nama);
        }
        ImGui::SameLine();
        if (ImGui::Button("Kirim Makanan")) {
            SendFood(targetID);
        }
        ImGui::SameLine();
        if (ImGui::Button("Kirim RP")) {
            SendRP(targetID);
        }
        ImGui::SameLine();
        if (ImGui::Button("Reset")) {
            ResetAll();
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
    while (sampapi::v03dl::RefInputBox() == nullptr) {
        Sleep(100);
    }

    sampapi::v03dl::RefInputBox()->AddCommand("sacredor", CmdSacredor);
    HookD3D9Device();

    return 0;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved) {
    if (ul_reason_for_call == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
        CreateThread(nullptr, 0, MainThread, hModule, 0, nullptr);
    }
    return TRUE;
}
