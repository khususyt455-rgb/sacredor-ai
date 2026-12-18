#include <windows.h>
#include <d3d9.h>
#include <string>
#include <vector>
#include <thread>
#include <chrono>
#include <sstream>

// Library eksternal yang perlu kamu masukkan ke project Visual Studio:
// 1. ImGui (imgui.h, imgui_impl_dx9.h, imgui_impl_win32.h)
// 2. Kiero (kiero.h) untuk hook DirectX9 EndScene & Reset
// 3. SAMPAPI (versi 0.3DL-R1) untuk register command & send chat
#include "imgui/imgui.h"
#include "imgui/backends/imgui_impl_dx9.h"
#include "imgui/backends/imgui_impl_win32.h"
#include "kiero/kiero.h"
#include "sampapi/0.3.DL-1/CChat.h"
#include "sampapi/0.3.DL-1/CInput.h"

extern LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

typedef long(__stdcall* EndScene)(LPDIRECT3DDEVICE9);
typedef LRESULT(CALLBACK* WNDPROC)(HWND, UINT, WPARAM, LPARAM);

static EndScene oEndScene = nullptr;
static WNDPROC oWndProc = nullptr;
static HWND window = nullptr;
static bool init = false;

// State UI
static bool showMenu = false;
static char targetID[16] = "";
static char billName[64] = "";
static int deliveryCity = 0;

// Menu quantities
static int ramen = 0, teriyaki = 0, padang = 0, samosa = 0;
static int matcha = 0, boba = 0, yuzu = 0, dimsum = 0, kakigori = 0;
static bool isSending = false;

// Helper kirim pesan chat / command SA-MP 0.3DL R1
void SendSampChat(const std::string& msg) {
    auto chat = sampapi::v03dl::RefChat();
    if (chat) {
        if (!msg.empty() && msg[0] == '/') {
            sampapi::v03dl::RefInputBox()->Send(msg.c_str());
        } else {
            sampapi::v03dl::RefChat()->AddMessage(0xFFFFFFFF, msg.c_str());
        }
    }
}

// Auto Bill Generator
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

    // Copy nilai saat ini agar aman di background thread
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

// Command handler /sacredor
void __cdecl CmdSacredor(const char* params) {
    showMenu = !showMenu;
}

LRESULT __stdcall WndProc(const HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
    if (showMenu && ImGui_ImplWin32_WndProcHandler(hWnd, uMsg, wParam, lParam)) {
        return true;
    }
    return CallWindowProc(oWndProc, hWnd, uMsg, wParam, lParam);
}

long __stdcall hkEndScene(LPDIRECT3DDEVICE9 pDevice) {
    if (!init) {
        D3DDEVICE_CREATION_PARAMETERS params;
        pDevice->GetCreationParameters(&params);
        window = params.hFocusWindow;

        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;

        ImGui_ImplWin32_Init(window);
        ImGui_ImplDX9_Init(pDevice);
        oWndProc = (WNDPROC)SetWindowLongPtr(window, GWL_WNDPROC, (LONG_PTR)WndProc);

        init = true;
    }

    if (showMenu) {
        ImGui_ImplDX9_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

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

DWORD WINAPI MainThread(LPVOID lpReserved) {
    // Tunggu sampai SA-MP 0.3DL R1 selesai dimuat
    while (sampapi::v03dl::RefInputBox() == nullptr) {
        Sleep(100);
    }

    // Daftarkan command /sacredor
    sampapi::v03dl::RefInputBox()->AddCommand("sacredor", CmdSacredor);

    // Hook DirectX 9 EndScene (index 42) menggunakan Kiero
    if (kiero::init(kiero::RenderType::D3D9) == kiero::Status::Success) {
        kiero::bind(42, (void**)&oEndScene, hkEndScene);
    }

    return 0;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved) {
    if (ul_reason_for_call == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
        CreateThread(nullptr, 0, MainThread, hModule, 0, nullptr);
    }
    return TRUE;
}

void __cdecl CmdSacredor(const char* params) {
    showMenu = !showMenu;
    SendSampChat(showMenu ? "[SacredOR] Menu DIBUKA" : "[SacredOR] Menu DITUTUP");
}
