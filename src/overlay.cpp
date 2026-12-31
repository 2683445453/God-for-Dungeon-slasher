#include "overlay.h"
#include "MinHook.h"
#include "imgui.h"
#include "imgui_impl_win32.h"
#include "vendor/imgui_impl_dx11.h"
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <mutex>
#include <deque>
#include <unordered_map>
#include <cmath>
#include <iterator>
#include <bit>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);
using Microsoft::WRL::ComPtr;
#include "native-skin.h"
namespace {
using Present = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using Resize = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
using Present1 = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
Present originalPresent = nullptr;
Resize originalResize = nullptr;
Present1 originalPresent1 = nullptr;
void* presentAddress = nullptr;
void* resizeAddress = nullptr;
void* present1Address = nullptr;
thread_local bool presenting = false;
ds::Shared* control = nullptr;
std::recursive_mutex mutex;
ComPtr<ID3D11Device> device;
ComPtr<ID3D11DeviceContext> context;
ComPtr<ID3D11RenderTargetView> target;
// Keep a reference while using this swap chain. No arbitrary hot-unload.
ComPtr<IDXGISwapChain> activeChain;
ImGuiContext* gui = nullptr;
ImVec2 panelScreen{};
HWND gameWindow = nullptr;
std::unordered_map<HWND,WNDPROC> previousProcs;
struct Message { HWND window; UINT message; WPARAM w; LPARAM l; };
std::deque<Message> input;
bool f2Down = false;
using ds::panel::Cue;
ds::panel::SoundSink soundSink=nullptr;
double lastTick=-1;
bool unlockPending=false,walletPending=false;
void Sound(ds::Shared* state,Cue cue) {
    if(!soundSink || !state)return;
    if(cue==Cue::Silence){soundSink(cue,0);return;}
    if(!ds::Read(state->panelSound))return;
    // Key repeat and repeated +/- presses should never turn into a buzz.
    if(cue==Cue::Tick) {
        const double now=ImGui::GetTime();
        if(now-lastTick<.075)return;
        lastTick=now;
    }
    nativeui::motion.cueAge=0;
    soundSink(cue,std::clamp(int(ds::Read(state->panelVolume)),1,100));
}
// A new session must not replay earlier results. Requests from different
// pages can be outstanding at the same time.
void ResultSound(ds::Shared* state,bool& pending,volatile LONG& field) {
    if(!pending)return;
    const LONG status=ds::Read(field);
    if(status==1 || status==2)return;
    pending=false;
    if(status!=0)Sound(state,status==3?Cue::Apply:Cue::Alert);
}
void ResetPanel() {
    nativeui::motion={};unlockPending=walletPending=false;
    lastTick=-1;
}
bool wasVisible = false, releasedClip = false;
RECT oldClip{};
void RestoreClip() {
    if (releasedClip && GetForegroundWindow() == gameWindow) ClipCursor(&oldClip);
    releasedClip=false;
}

bool Connected() {
    return control && ds::Read(control->state) == ds::Ready &&
        ds::Fresh(GetTickCount(), DWORD(ds::Read(control->clientHeartbeat)));
}
bool Visible() { return Connected() && ds::Read(control->panelVisible) != 0; }
bool IsInput(UINT m) {
    return (m >= WM_MOUSEFIRST && m <= WM_MOUSELAST) || (m >= WM_KEYFIRST && m <= WM_KEYLAST) ||
        m == WM_INPUT || m == WM_SETCURSOR;
}
LRESULT CALLBACK GameProc(HWND hwnd, UINT message, WPARAM w, LPARAM l) {
    WNDPROC next;
    bool capture;
    {
        std::lock_guard lock(mutex);
        auto found=previousProcs.find(hwnd);next=found==previousProcs.end()?nullptr:found->second;
        capture = hwnd==gameWindow && Visible() && IsInput(message);
        // Queue backend input on the render thread; ImGui is not thread-safe.
        if (hwnd==gameWindow && gui && Visible() && message != WM_INPUT && input.size() < 1024)
            input.push_back({hwnd, message, w, l});
        if (capture && message == WM_SETCURSOR && LOWORD(l) == HTCLIENT) {
            SetCursor(LoadCursorW(nullptr, IDC_ARROW)); return TRUE;
        }
    }
    // WM_INPUT requires default processing to release the system's input handle.
    if (capture) { if (message == WM_INPUT) return DefWindowProcW(hwnd, message, w, l); return 0; }
    LRESULT result=next ? CallWindowProcW(next, hwnd, message, w, l) : DefWindowProcW(hwnd, message, w, l);
    if(message==WM_NCDESTROY) {std::lock_guard lock(mutex);previousProcs.erase(hwnd);}
    return result;
}
bool MakeTarget(IDXGISwapChain* chain) {
    ComPtr<ID3D11Texture2D> buffer;
    return SUCCEEDED(chain->GetBuffer(0, IID_PPV_ARGS(&buffer))) &&
        SUCCEEDED(device->CreateRenderTargetView(buffer.Get(), nullptr, &target));
}
void Cleanup() {
    if(wasVisible)Sound(control,Cue::Silence);
    RestoreClip(); wasVisible=false;ResetPanel();
    auto previous=previousProcs.find(gameWindow);
    if (gameWindow && previous!=previousProcs.end() && IsWindow(gameWindow) &&
        reinterpret_cast<WNDPROC>(GetWindowLongPtrW(gameWindow, GWLP_WNDPROC)) == GameProc) {
        SetWindowLongPtrW(gameWindow, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(previous->second));
        previousProcs.erase(previous);
    }
    // If another overlay subclasses after us, keep forwarding its call chain.
    // Erase that entry when its window is destroyed instead of losing game input.
    gameWindow = nullptr;
    if (gui) {
        ImGui::SetCurrentContext(gui);
        ImGui_ImplDX11_Shutdown(); ImGui_ImplWin32_Shutdown(); ImGui::DestroyContext(gui); gui = nullptr;
    }
    nativeui::Clear();panelScreen=ImVec2();
    input.clear(); target.Reset(); context.Reset(); device.Reset(); activeChain.Reset();
}
bool Initialize(IDXGISwapChain* chain) {
    DXGI_SWAP_CHAIN_DESC desc{}; DWORD pid = 0;
    if (FAILED(chain->GetDesc(&desc)) || !desc.OutputWindow) return false;
    GetWindowThreadProcessId(desc.OutputWindow, &pid);
    if (pid != GetCurrentProcessId()) return false;
    if (FAILED(chain->GetDevice(IID_PPV_ARGS(&device)))) return false;
    device->GetImmediateContext(&context);
    if (!MakeTarget(chain)) { context.Reset(); device.Reset(); return false; }
    gui = ImGui::CreateContext(); ImGui::SetCurrentContext(gui);
    auto& io = ImGui::GetIO(); io.IniFilename = nullptr; io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    // Never change the game's OS cursor. Draw a cursor only while the panel is open.
    io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
    if(nativeui::Load(device.Get())) {
        ImFontConfig config;config.FontDataOwnedByAtlas=false;
        io.Fonts->AddFontFromMemoryTTF(nativeui::font.data(),int(nativeui::font.size()),24.0f,&config,io.Fonts->GetGlyphRangesChineseFull());
    } else {
        wchar_t windows[32768];char fontPath[32768];
        if(GetWindowsDirectoryW(windows,DWORD(std::size(windows)))) {
            wcscat_s(windows,L"\\Fonts\\msyhbd.ttc");
            WideCharToMultiByte(CP_UTF8,0,windows,-1,fontPath,int(std::size(fontPath)),nullptr,nullptr);
            io.Fonts->AddFontFromFileTTF(fontPath,24.0f,nullptr,io.Fonts->GetGlyphRangesChineseFull());
        }
    }
    if(io.Fonts->Fonts.empty())io.Fonts->AddFontDefault();
    ImGui::StyleColorsDark(); auto& style = ImGui::GetStyle();
    style.WindowRounding = 0; style.FrameRounding = 0; style.GrabRounding = 0;
    style.TabRounding = 0; style.ScrollbarRounding = 0;
    style.WindowPadding = ImVec2(24, 18); style.FramePadding = ImVec2(9, 7);
    style.ItemSpacing = ImVec2(12, 10); style.WindowBorderSize = 2; style.FrameBorderSize = 1;
    style.Colors[ImGuiCol_WindowBg] = ImVec4(.025f,.022f,.035f,.96f);
    style.Colors[ImGuiCol_Text] = ImVec4(.96f,.95f,.91f,1);
    style.Colors[ImGuiCol_TextDisabled] = ImVec4(.62f,.60f,.58f,1);
    style.Colors[ImGuiCol_Border] = ImVec4(.41f,.43f,.51f,1);
    style.Colors[ImGuiCol_CheckMark] = ImVec4(.95f,.80f,.40f,1);
    style.Colors[ImGuiCol_Button]=ImVec4(.20f,.21f,.28f,1);
    style.Colors[ImGuiCol_ButtonHovered]=ImVec4(.36f,.31f,.23f,1);
    style.Colors[ImGuiCol_ButtonActive]=ImVec4(.52f,.38f,.15f,1);
    style.Colors[ImGuiCol_FrameBg] = ImVec4(.064f,.065f,.097f,1);
    style.Colors[ImGuiCol_FrameBgHovered] = ImVec4(.24f,.20f,.12f,1);
    style.Colors[ImGuiCol_FrameBgActive] = ImVec4(.34f,.27f,.12f,1);
    style.Colors[ImGuiCol_SliderGrab]=ImVec4(.90f,.70f,.31f,1);
    style.Colors[ImGuiCol_SliderGrabActive]=ImVec4(1,.87f,.46f,1);
    style.Colors[ImGuiCol_Header]=ImVec4(.36f,.30f,.20f,1);
    style.Colors[ImGuiCol_HeaderHovered]=ImVec4(.44f,.34f,.18f,1);
    style.Colors[ImGuiCol_HeaderActive]=ImVec4(.55f,.41f,.19f,1);
    style.Colors[ImGuiCol_NavCursor]=ImVec4(.97f,.79f,.34f,1);
    style.Colors[ImGuiCol_Tab] = ImVec4(.08f,.07f,.10f,1);
    style.Colors[ImGuiCol_TabHovered] = ImVec4(.32f,.26f,.13f,1);
    style.Colors[ImGuiCol_TabSelected] = ImVec4(.38f,.29f,.12f,1);
    style.Colors[ImGuiCol_Separator] = ImVec4(.65f,.60f,.45f,.65f);
    style.Colors[ImGuiCol_ScrollbarBg] = ImVec4(.025f,.022f,.035f,1);
    style.Colors[ImGuiCol_ScrollbarGrab] = ImVec4(.48f,.44f,.34f,1);
    gameWindow = desc.OutputWindow;
    if (!ImGui_ImplWin32_Init(gameWindow)) {
        ImGui::DestroyContext(gui); gui = nullptr; target.Reset(); context.Reset(); device.Reset(); gameWindow = nullptr; return false;
    }
    if (!ImGui_ImplDX11_Init(device.Get(), context.Get())) {
        ImGui_ImplWin32_Shutdown(); ImGui::DestroyContext(gui); gui = nullptr;
        target.Reset(); context.Reset(); device.Reset(); gameWindow = nullptr; return false;
    }
    if(previousProcs.find(gameWindow)==previousProcs.end()) {
        SetLastError(0);
        auto original=reinterpret_cast<WNDPROC>(SetWindowLongPtrW(gameWindow,GWLP_WNDPROC,reinterpret_cast<LONG_PTR>(&GameProc)));
        if(!original) { Cleanup(); return false; }
        previousProcs.emplace(gameWindow,original);
    }
    activeChain = chain; ds::Set(control->overlayState, 2); return true;
}
void Frame(IDXGISwapChain* chain) {
    std::lock_guard lock(mutex);
    if (!Connected()) {
        if(control)ds::Set(control->panelVisible,0);
        if(wasVisible)Sound(control,Cue::Silence);
        input.clear(); RestoreClip(); wasVisible=false; return;
    }
    if (activeChain && activeChain.Get() != chain) {
        DXGI_SWAP_CHAIN_DESC incoming{};
        // Accept a replacement for the same game window; ignore other windows.
        if (IsWindow(gameWindow) && device->GetDeviceRemovedReason() == S_OK &&
            (FAILED(chain->GetDesc(&incoming)) || incoming.OutputWindow!=gameWindow)) return;
        Cleanup();
    }
    if (!gui && !Initialize(chain)) return;
    ImGui::SetCurrentContext(gui);
    LONG command = InterlockedExchange(&control->panelCommand, 0);
    if (command == 1) ds::Set(control->panelVisible, !ds::Read(control->panelVisible));
    else if (command == 2) ds::Set(control->panelVisible, 1);
    else if (command == 3) ds::Set(control->panelVisible, 0);
    bool down = (GetAsyncKeyState(VK_F2) & 0x8000) != 0;
    ds::PanelKey(control,down,GetForegroundWindow() == gameWindow,f2Down);
    if ((GetAsyncKeyState(VK_F8)&0x8000) && GetForegroundWindow() == gameWindow) {
        if(Visible() && ds::Read(control->enabled))Sound(control,Cue::Disable);
        ds::Disable(control);
    }
    if (!Visible()) {
        if(wasVisible)Sound(control,Cue::Close);
        input.clear(); RestoreClip(); wasVisible=false; return;
    }
    if (!target && !MakeTarget(chain)) return;
    if (!wasVisible) {
        // Key-up messages while hidden do not enter the backend. Discard old
        // mouse/key state when reopening, so no button remains stuck down.
        auto& io=ImGui::GetIO();io.ClearEventsQueue();io.ClearInputKeys();io.ClearInputMouse();
        ResetPanel();
        Sound(control,Cue::Open);
        wasVisible=true;
    }
    while (!input.empty()) {
        auto event = input.front(); input.pop_front();
        ImGui_ImplWin32_WndProcHandler(event.window, event.message, event.w, event.l);
    }
    ImGui_ImplDX11_NewFrame(); ImGui_ImplWin32_NewFrame();
    // Unity can confine the pointer while playing; let the visible menu use it.
    if (GetForegroundWindow() == gameWindow) {
        if(!releasedClip)releasedClip=GetClipCursor(&oldClip)!=FALSE;
        ClipCursor(nullptr);
    } else { releasedClip=false; }
    ImGui::GetIO().MouseDrawCursor = true;
    ImGui::NewFrame(); ds::DrawPanel(control); ImGui::Render();
    // Preserve every output slot plus stages the standard backend clears.
    ID3D11RenderTargetView* oldTargets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ComPtr<ID3D11DepthStencilView> depth;
    context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, oldTargets, &depth);
    ComPtr<ID3D11HullShader> hull; ComPtr<ID3D11DomainShader> domain; ComPtr<ID3D11ComputeShader> compute;
    ID3D11ClassInstance* hc[256]{}, *dc[256]{}, *cc[256]{}; UINT hn=256,dn=256,cn=256;
    context->HSGetShader(&hull,hc,&hn); context->DSGetShader(&domain,dc,&dn); context->CSGetShader(&compute,cc,&cn);
    ID3D11RenderTargetView* view = target.Get(); context->OMSetRenderTargets(1, &view, nullptr);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, oldTargets, depth.Get());
    context->HSSetShader(hull.Get(),hc,hn); context->DSSetShader(domain.Get(),dc,dn); context->CSSetShader(compute.Get(),cc,cn);
    for (auto* t : oldTargets) if (t) t->Release();
    for (UINT i=0;i<hn;++i)hc[i]->Release(); for(UINT i=0;i<dn;++i)dc[i]->Release(); for(UINT i=0;i<cn;++i)cc[i]->Release();
    InterlockedIncrement64(&control->overlayFrames);
}
HRESULT STDMETHODCALLTYPE OnPresent(IDXGISwapChain* chain, UINT sync, UINT flags) {
    if (presenting) return originalPresent(chain,sync,flags);
    presenting=true;
    if (!(flags & DXGI_PRESENT_TEST)) Frame(chain);
    HRESULT result = originalPresent(chain, sync, flags);
    presenting=false;
    if (result == DXGI_ERROR_DEVICE_REMOVED || result == DXGI_ERROR_DEVICE_RESET) {
        std::lock_guard lock(mutex); if (chain == activeChain.Get()) Cleanup();
    }
    return result;
}
HRESULT STDMETHODCALLTYPE OnPresent1(IDXGISwapChain1* chain, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* parameters) {
    if(presenting)return originalPresent1(chain,sync,flags,parameters);
    presenting=true;
    if (!(flags & DXGI_PRESENT_TEST)) Frame(chain);
    HRESULT result=originalPresent1(chain,sync,flags,parameters);presenting=false;
    if(result==DXGI_ERROR_DEVICE_REMOVED || result==DXGI_ERROR_DEVICE_RESET) {
        std::lock_guard lock(mutex);if(chain==activeChain.Get())Cleanup();
    }
    return result;
}
HRESULT STDMETHODCALLTYPE OnResize(IDXGISwapChain* chain, UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags) {
    std::lock_guard lock(mutex);
    if (chain == activeChain.Get()) target.Reset();
    return originalResize(chain, count, width, height, format, flags);
}
// Panel text colors. Warning and error colors are reserved for states that
// need the player's action.
const ImVec4 MutedText(.74f,.76f,.81f,1);
const ImVec4 AccentText(.98f,.82f,.42f,1);
const ImVec4 GoodText(.48f,.90f,.75f,1);
const ImVec4 WarnText(1,.71f,.33f,1);
const ImVec4 BadText(1,.47f,.40f,1);
constexpr ImGuiInputTextFlags ApplyOnEnter=ImGuiInputTextFlags_EnterReturnsTrue;
// Window-local right edge for wrapped text (0: the window's own edge) and x of
// the value inputs. Inside the scrolling list both leave room for a scrollbar,
// so the layout does not shift or overflow when the scrollbar appears.
float wrapRight=0,valueColumn=0;

float DetailSize() {return nativeui::S(23);}
float LabelIndent() {return ImGui::GetFrameHeight()+ImGui::GetStyle().ItemInnerSpacing.x;}
float ValueWidth() {return nativeui::S(200);}
float UnitWidth() {return nativeui::S(34);}
bool Compact() {return ImGui::GetIO().DisplaySize.y<nativeui::S(850);}
void Gap(float height) {
    if(Compact()) {
        if(height<=4)return;
        height=2;
    }
    ImGui::Dummy(ImVec2(0,nativeui::S(height)));
}
void RowEnd() {Gap(8);}
void Explain(float indent,const ImVec4& color,const char* format,va_list args) {
    if(indent>0)ImGui::Indent(indent);
    ImGui::PushFont(nullptr,DetailSize());ImGui::PushStyleColor(ImGuiCol_Text,color);
    ImGui::PushTextWrapPos(wrapRight);ImGui::TextWrappedV(format,args);ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();ImGui::PopFont();
    if(indent>0)ImGui::Unindent(indent);
}
// A line below a switch, aligned with the switch label.
void Detail(const ImVec4& color,const char* format,...) {
    va_list args;va_start(args,format);Explain(LabelIndent(),color,format,args);va_end(args);
}
// A line for a whole section, aligned with the section title.
void Note(const ImVec4& color,const char* format,...) {
    va_list args;va_start(args,format);Explain(0,color,format,args);va_end(args);
}
void Section(const char* title,bool first=false) {
    using namespace nativeui;
    if(!first)Gap(8);
    const ImVec2 at=ImGui::GetCursorScreenPos();
    const float right=at.x+ImGui::GetContentRegionAvail().x;
    ImGui::PushFont(nullptr,S(24));
    const float mid=at.y+ImGui::GetTextLineHeight()*.5f;
    Diamond({at.x+S(6),mid},S(6),IM_COL32(225,173,74,255));
    Diamond({at.x+S(6),mid},S(2),IM_COL32(255,238,170,255));
    ImGui::SetCursorPosX(ImGui::GetCursorPosX()+S(20));
    ImGui::TextColored(AccentText,"%s",title);
    const float start=ImGui::GetItemRectMax().x+S(12);
    ImGui::PopFont();
    if(right>start) {
        const ImU32 gold=ImGui::GetColorU32(IM_COL32(201,164,94,105));
        const ImU32 edge=ImGui::GetColorU32(IM_COL32(201,164,94,18));
        ImGui::GetWindowDrawList()->AddRectFilledMultiColor({start,mid},{right,mid+S(2)},gold,edge,edge,gold);
    }
    Gap(2);
}
int EnabledCount(ds::Shared* state,LONG mask) {
    return std::popcount(unsigned(ds::Read(state->enabled)&ds::Read(state->available)&mask));
}
// 1234567 -> "1,234,567". Keeps the sign of an overflowed negative balance.
const char* Grouped(LONG value,char (&text)[32]) {
    char digits[16];const long long number=value;
    std::snprintf(digits,sizeof(digits),"%lld",number<0?-number:number);
    const size_t length=std::strlen(digits);size_t at=0;
    if(number<0)text[at++]='-';
    for(size_t i=0;i<length;++i) {
        if(i && (length-i)%3==0)text[at++]=',';
        text[at++]=digits[i];
    }
    text[at]=0;return text;
}
bool CheckBox(const char* label,bool& on,bool available=true) {
    using namespace nativeui;
    ImGui::BeginDisabled(!available);
    const ImVec2 at=ImGui::GetCursorScreenPos();
    const float side=ImGui::GetFrameHeight();
    const ImVec2 end(at.x+side,at.y+side);
    const ImVec4 transparent(0,0,0,0);
    for(auto color:{ImGuiCol_FrameBg,ImGuiCol_FrameBgHovered,ImGuiCol_FrameBgActive,ImGuiCol_CheckMark,ImGuiCol_CheckboxSelectedBg})
        ImGui::PushStyleColor(color,transparent);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize,0);
    const bool changed=ImGui::Checkbox(label,&on);
    ImGui::PopStyleVar();ImGui::PopStyleColor(5);
    if(ImGui::IsItemVisible()) {
        const float hot=motion.Hover(),held=motion.Press(),flash=motion.Flash(changed);
        const float pad=S(5);
        auto* draw=ImGui::GetWindowDrawList();
        Image(Slot,at,end);
        const ImU32 border=on?IM_COL32(247,193,82,255):IM_COL32(109,113,130,255);
        draw->AddRectFilled({at.x+pad,at.y+pad},{end.x-pad,end.y-pad},
            ImGui::GetColorU32(on?IM_COL32(85,61,29,255):IM_COL32(19,20,29,255)));
        draw->AddRect({at.x+S(2),at.y+S(2)},{end.x-S(2),end.y-S(2)},ImGui::GetColorU32(border),0,S(2));
        // Keep feedback outside the mark even on the exact click frame.
        if(hot>0 || held>0 || flash>0) {
            const float inset=S(1+held*3);
            draw->AddRect({at.x+inset,at.y+inset},{end.x-inset,end.y-inset},
                ImGui::GetColorU32(IM_COL32(255,228,145,int(245*std::max({hot,held,flash})))),0,S(2));
            const float y=end.y-S(2);
            const float x=end.x+ImGui::GetStyle().ItemInnerSpacing.x;
            draw->AddRectFilled({x,y},{x+(ImGui::GetItemRectMax().x-x)*hot,y+S(2)},
                ImGui::GetColorU32(IM_COL32(235,187,95,170)));
        }
        if(on) {
            const float inset=S(7);
            Image(Check,{at.x+inset,at.y+inset},{end.x-inset,end.y-inset},IM_COL32(255,222,132,255));
        }
        if(flash>0) {
            const float r=S(5*flash);
            Diamond({end.x-S(4),at.y+S(5)},r,IM_COL32(255,244,186,255));
            Diamond({at.x+S(4),end.y-S(5)},r,IM_COL32(255,244,186,255));
        }
    }
    ImGui::EndDisabled();
    return changed;
}
bool Toggle(ds::Shared* state,const char* label,ds::Feature feature) {
    bool on=(ds::Read(state->enabled)&feature)!=0;
    if(CheckBox(label,on,(ds::Read(state->available)&feature)!=0)) {
        ds::SetFeature(state,feature,on);
        Sound(state,on?Cue::Enable:Cue::Disable);
    }
    return on;
}
void Adjust(ds::Shared* state,volatile LONG& value,LONG next) {
    if(ds::Read(value)==next)return;
    ds::Set(value,next);
    Sound(state,Cue::Tick);
}
// A value stays editable while its switch is off, so it can be prepared
// before enabling. The dimmed style shows that it is not in effect yet.
void BeginValue(bool active) {
    ImGui::SameLine(valueColumn);ImGui::SetNextItemWidth(ValueWidth());
    if(!active)ImGui::PushStyleVar(ImGuiStyleVar_Alpha,ImGui::GetStyle().Alpha*.55f);
}
void EndValue(bool active,const char* unit) {
    ImGui::SameLine(0,ImGui::GetStyle().ItemInnerSpacing.x);ImGui::TextUnformatted(unit);
    if(!active)ImGui::PopStyleVar();
}
void Switch(ds::Shared* state,const char* label,ds::Feature feature,const char* detail) {
    Toggle(state,label,feature);Detail(MutedText,"%s",detail);RowEnd();
}
// Two short switches on one line.
void SwitchPair(ds::Shared* state,const char* left,ds::Feature a,const char* right,ds::Feature b) {
    const float start=ImGui::GetCursorPosX(),half=start+(wrapRight-start)*.5f;
    Toggle(state,left,a);ImGui::SameLine(half);Toggle(state,right,b);
}
void Multiplier(ds::Shared* state,const char* label,ds::Feature feature,volatile LONG& field,const char* detail) {
    const bool on=Toggle(state,label,feature);
    ImGui::PushID(label);BeginValue(on);
    float value=ds::Read(field)/1000.0f;
    if(ImGui::InputFloat("##factor",&value,.5f,10,"%.2f",ApplyOnEnter)&&std::isfinite(value))
        Adjust(state,field,ds::NormalizeMultiplier(int(std::lround(std::clamp(value,.1f,1000.0f)*1000))));
    EndValue(on,"倍");ImGui::PopID();
    Detail(MutedText,"%s",detail);RowEnd();
}
// Capacity status values are defined in protocol.h.
void CapacityStatus(LONG status) {
    if(status==2)Detail(WarnText,"%s","超出的格子里还有物品，清空后才会缩小，现有物品不会丢失。");
    else if(status==3)Detail(WarnText,"%s","游戏的角色、圣器或技能窗口正在打开，关闭后自动应用。");
    else if(status==-1)Detail(BadText,"%s","格子界面适配失败，请关闭游戏内窗口后重试。");
    else if(status<-1)Detail(BadText,"%s","续局存档读取失败，已暂停自动存档。请重启游戏，先注入再继续。");
}
void Usage(const char* verb,LONG used,LONG total,const char* suffix="") {
    if(total>0)Detail(MutedText,"%s %ld / %ld 格%s",verb,used,total,suffix);
    else Detail(MutedText,"%s","尚未读取格子占用。");
}
void Capacity(ds::Shared* state,const char* label,ds::Feature feature,volatile LONG& value,
              volatile LONG& occupied,volatile LONG& allowed,volatile LONG& status,const char* verb) {
    const bool on=Toggle(state,label,feature);
    ImGui::PushID(label);BeginValue(on);
    int count=ds::Read(value);
    if(ImGui::InputInt("##slots",&count,1,5,ApplyOnEnter))Adjust(state,value,std::clamp(count,6,50));
    EndValue(on,"格");ImGui::PopID();
    Usage(verb,ds::Read(occupied),ds::Read(allowed));
    CapacityStatus(ds::Read(status));RowEnd();
}
// A labelled value below a switch, e.g. one of the two drop chances.
void SubValue(ds::Shared* state,const char* label,volatile LONG& field,bool active) {
    ImGui::Indent(LabelIndent());ImGui::AlignTextToFramePadding();
    ImGui::TextColored(active?ImGui::GetStyleColorVec4(ImGuiCol_Text):MutedText,"%s",label);
    ImGui::Unindent(LabelIndent());
    ImGui::PushID(label);BeginValue(active);
    float value=ds::Read(field)/100.0f;
    if(ImGui::InputFloat("##chance",&value,1,10,"%.2f",ApplyOnEnter)&&std::isfinite(value))
        Adjust(state,field,LONG(std::lround(std::clamp(value,0.0f,100.0f)*100)));
    EndValue(active,"%");ImGui::PopID();
}
void KeyLine(const char* key,const char* text) {
    ImGui::PushFont(nullptr,DetailSize());
    ImGui::TextColored(AccentText,"%s",key);ImGui::SameLine(nativeui::S(56));
    ImGui::PushStyleColor(ImGuiCol_Text,MutedText);
    ImGui::PushTextWrapPos(wrapRight);ImGui::TextUnformatted(text);ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
    ImGui::PopFont();
}

void CombatPage(ds::Shared* state) {
    using namespace ds;
    Section("战斗",true);
    Switch(state,"无敌",God,"不受攻击、事件和异常状态伤害。");
    Switch(state,"技能无冷却",NoCooldown,"普通技能、增益技能和武器技能无冷却，武器技能次数自动恢复。");
    Multiplier(state,"伤害倍率",Damage,state->damageMultiplier,"对怪物造成的伤害和伤害数字按倍率放大。");
    Section("移动");
    Switch(state,"无限冲刺",InfiniteDash,"冲刺不消耗次数，可以连续冲刺。");
    Switch(state,"无限跳跃",InfiniteJump,"空中可以继续跳跃。");
}
void IncomePage(ds::Shared* state) {
    using namespace ds;
    Section("关卡内",true);
    Multiplier(state,"金币获取倍率",Gold,state->goldMultiplier,"本局拾取的金币，单次最多 100 万。");
    Section("结算与领取");
    Multiplier(state,"结算奖励倍率",Reward,state->rewardMultiplier,"结算的祈祷石、灵魂石和裂隙石；钻石倍率未开启时，结算钻石也按此倍率。");
    Multiplier(state,"钻石领取倍率",Diamond,state->diamondMultiplier,"所有钻石收入；开启后结算钻石改按此倍率。");
    Multiplier(state,"符文粉末倍率",RunePowder,state->runePowderMultiplier,"手动分解和背包溢出自动分解获得的符文粉末。");
}
void CapacityPage(ds::Shared* state) {
    using namespace ds;
    Section("装备栏",true);
    Capacity(state,"圣器装备格数",ArtifactCapacity,state->artifactSlots,state->artifactEquipped,state->artifactAllowed,state->artifactStatus,"已装备");
    Capacity(state,"普通技能装备格数",SkillCapacity,state->skillSlots,state->skillEquipped,state->skillAllowed,state->skillStatus,"已装备");
    Toggle(state,"增益技能扩展至 6 格",BuffCapacity);
    Usage("已装备",Read(state->buffEquipped),Read(state->buffAllowed),"，原生 2 格");
    CapacityStatus(Read(state->buffStatus));RowEnd();
    Section("背包");
    Capacity(state,"圣器背包格数",ArtifactInventoryCapacity,state->inventorySlots,state->inventoryOccupied,state->inventoryAllowed,state->inventoryStatus,"已存放");
    Capacity(state,"技能背包格数",SkillInventoryCapacity,state->skillInventorySlots,state->skillInventoryOccupied,state->skillInventoryAllowed,state->skillInventoryStatus,"已存放");
}
void UnlockPage(ds::Shared* state) {
    using namespace ds;
    Section("临时解锁",true);
    Note(MutedText,"%s","只对未拥有的内容生效，重新进入选择界面后可见；关闭开关即恢复原有归属，不产生购买记录。");
    Gap(2);
    SwitchPair(state,"全部角色",Characters,"全部武器",Weapons);
    SwitchPair(state,"角色皮肤与大厅背景",Skins,"全部宠物",Pets);
    Section("永久解锁");
    Note(MutedText,"%s","直接写入本地存档，无法通过开关撤销。完成后重新打开图鉴或选择界面查看。");
    Gap(2);
    const LONG status=Read(state->unlockStatus);
    ImGui::BeginDisabled(status==1||status==2);
    if(nativeui::Button("一键永久解锁技能和圣物",nativeui::Size(400,54),true)){
        if(RequestUnlockAll(state)) {unlockPending=true;Sound(state,Cue::Tick);}
        else Sound(state,Cue::Alert);
    }
    ImGui::EndDisabled();
    if(status==1)Note(AccentText,"%s","等待游戏就绪……");
    else if(status==2)Note(AccentText,"%s","正在写入并校验……");
    else if(status==3)Note(GoodText,"永久解锁校验通过：技能 %ld 个，圣物 %ld 个（含已拥有）。",Read(state->unlockedSkills),Read(state->unlockedArtifacts));
    else if(status<0)Note(BadText,"解锁失败：%s。已处理技能 %ld 个、圣物 %ld 个，可再次尝试。",
        UnlockErrorLabel(Read(state->unlockError)),Read(state->unlockedSkills),Read(state->unlockedArtifacts));
    Section("罪恶点数");
    const bool on=Toggle(state,"自定义罪恶总点数",Sin);
    ImGui::PushID("sin");BeginValue(on);
    int points=Read(state->sinPoints);
    if(ImGui::InputInt("##points",&points,1,10,ApplyOnEnter))Adjust(state,state->sinPoints,std::clamp(points,0,MaxSinPoints));
    EndValue(on,"点");ImGui::PopID();
    Detail(MutedText,"%s","可分配的罪恶总点数 0–140，七项各最多 20 点；修改后重新打开罪恶分配页。");
}
void RunePage(ds::Shared* state) {
    using namespace ds;
    Section("重铸与精炼",true);
    Switch(state,"符文重铸与精炼最高值",RuneMaximum,"精炼数值和重铸出的新属性取当前品质最高档；品质和锁定属性不变，材料照常消耗。");
    Section("挑战模式掉落");
    const bool rate=Toggle(state,"自定义挑战符文掉落率",ChallengeRate);
    Detail(MutedText,"%s","原生约为普通怪 0.02%、首领 1%，掉落品质权重不变。");
    SubValue(state,"普通怪掉落率",state->challengeNormalChance,rate);
    SubValue(state,"首领掉落率",state->challengeBossChance,rate);
    RowEnd();
    const bool quantity=Toggle(state,"增加符文掉落数量",ChallengeQuantity);
    ImGui::PushID("quantity");BeginValue(quantity);
    int count=Read(state->challengeQuantity);
    if(ImGui::InputInt("##count",&count,1,5,ApplyOnEnter))Adjust(state,state->challengeQuantity,std::clamp(count,1,MaxChallengeQuantity));
    EndValue(quantity,"倍");ImGui::PopID();
    Detail(MutedText,"%s","每次掉落的符文数量变为设定倍数，1–20 倍；待领取满 2000 个后不再追加，背包溢出照常分解。");
}
void WalletPage(ds::Shared* state) {
    using namespace ds;
    const float field=nativeui::S(150);
    char amount[32];
    int selected=std::clamp(int(Read(state->walletSelection)),0,WalletCount-1);
    ImGui::AlignTextToFramePadding();ImGui::TextUnformatted("货币类型");ImGui::SameLine(field);
    ImGui::SetNextItemWidth(wrapRight-field);
    if(ImGui::BeginCombo("##wallet",Wallets[selected].label)) {
        for(int i=0;i<WalletCount;++i) {
            if(ImGui::Selectable(Wallets[i].label,i==selected)){Adjust(state,state->walletSelection,i);selected=i;}
            if(i==selected)ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    Gap(4);
    const bool read=Read(state->walletReadIndex)==selected;
    const LONG readStatus=Read(state->walletReadStatus),balance=Read(state->walletBalance);
    ImGui::AlignTextToFramePadding();ImGui::TextUnformatted("当前余额");ImGui::SameLine(field);
    if(read&&readStatus==1)ImGui::TextColored(balance<0?WarnText:AccentText,"%s",Grouped(balance,amount));
    else if(read&&readStatus<0)ImGui::TextColored(MutedText,"%s","暂时无法读取");
    else ImGui::TextColored(MutedText,"%s","正在读取……");
    ImGui::Indent(field);
    if(read&&readStatus==1&&balance<0)Note(WarnText,"%s","余额已溢出为负数，输入正常的目标余额并应用即可修复。");
    if(read&&readStatus<0)Note(MutedText,"%s","本局金币需进入关卡后读取，其他货币需等待存档加载完成。");
    ImGui::Unindent(field);
    Gap(4);
    ImGui::AlignTextToFramePadding();ImGui::TextUnformatted("目标余额");ImGui::SameLine(field);
    int64_t wanted=Read(state->walletTargets[selected]);const int64_t step=1,fast=100;
    ImGui::SetNextItemWidth(nativeui::S(330));
    if(ImGui::InputScalar("##target",ImGuiDataType_S64,&wanted,&step,&fast,"%lld",ApplyOnEnter))
        Adjust(state,state->walletTargets[selected],LONG(std::clamp<int64_t>(wanted,0,INT_MAX)));
    ImGui::Indent(field);
    Note(MutedText,"%s","范围 0–2,147,483,647，输入后按回车确认。");
    Gap(6);
    const LONG status=Read(state->walletStatus);
    ImGui::BeginDisabled(status==1||status==2);
    if(nativeui::Button("应用货币余额",nativeui::Size(330,56),true)){
        if(RequestWallet(state)) {walletPending=true;Sound(state,Cue::Tick);}
        else Sound(state,Cue::Alert);
    }
    ImGui::EndDisabled();
    if(status==1)Note(AccentText,"%s","等待游戏处理……");
    else if(status==2)Note(AccentText,"%s","正在应用……");
    else if(status==3&&ValidWallet(Read(state->walletRequestIndex)))
        Note(GoodText,"已应用：%s → %s",Wallets[Read(state->walletRequestIndex)].label,Grouped(Read(state->walletRequestTarget),amount));
    else if(status<0)Note(BadText,"应用失败：%s",WalletErrorLabel(Read(state->walletError)));
    ImGui::Unindent(field);
    Section("说明");
    Note(MutedText,"%s","只记住输入值，下次注入不会自动修改余额。手动设置的余额不叠加收益倍率；金币只属于本局，活动货币按期分别保存，过期活动不会因此重新开放。");
}
void SetSound(ds::Shared* state,bool enabled) {
    ds::Set(state->panelSound,enabled);
    Sound(state,enabled?Cue::Enable:Cue::Silence);
}
void Volume(ds::Shared* state) {
    using namespace nativeui;
    int volume=std::clamp(int(ds::Read(state->panelVolume)),1,100);
    ImGui::AlignTextToFramePadding();ImGui::TextUnformatted("音量");
    ImGui::SameLine(S(86));ImGui::SetNextItemWidth(wrapRight-S(310));
    // Keep the slider's mouse and keyboard handling. Reserve a separate
    // column for the readout so the thumb can never cover the percentage.
    ImGui::PushStyleVar(ImGuiStyleVar_GrabMinSize,S(14));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize,0);
    for(auto color:{ImGuiCol_SliderGrab,ImGuiCol_SliderGrabActive,ImGuiCol_FrameBg,ImGuiCol_FrameBgHovered,ImGuiCol_FrameBgActive})
        ImGui::PushStyleColor(color,ImVec4(0,0,0,0));
    if(ImGui::SliderInt("##volume",&volume,1,100,"",ImGuiSliderFlags_AlwaysClamp|ImGuiSliderFlags_NoInput))
        ds::Set(state->panelVolume,volume);
    ImGui::PopStyleColor(5);ImGui::PopStyleVar(2);
    if(ImGui::IsItemDeactivatedAfterEdit())Sound(state,Cue::Tick);
    const ImVec2 a=ImGui::GetItemRectMin(),b=ImGui::GetItemRectMax();
    const float hot=motion.Hover(),held=motion.Press(),mid=(a.y+b.y)*.5f;
    const float edge=S(7)+2,track=b.x-a.x-2*edge;
    const float thumb=a.x+edge+track*(volume-1)/99;
    auto* draw=ImGui::GetWindowDrawList();
    const float half=S(6+2*hot);
    for(int i=0;i<32;++i) {
        const float x=a.x+edge+track*i/32;
        const float right=x+track/32-S(2);
        const ImU32 fill=x<thumb?IM_COL32(230,169,66,255):IM_COL32(75,77,95,255);
        draw->AddRectFilled({x,mid-half},{right,mid+half},ImGui::GetColorU32(fill));
    }
    const float h=S(14+held*3);
    draw->AddRectFilled({thumb-S(7),mid-h},{thumb+S(7),mid+h},ImGui::GetColorU32(IM_COL32(137,82,29,255)));
    draw->AddRectFilled({thumb-S(5),mid-h+S(2)},{thumb+S(5),mid+h-S(2)},ImGui::GetColorU32(IM_COL32(255,220,135,255)));
    Diamond({thumb,mid},S(3),IM_COL32(255,248,212,255));
    ImGui::SameLine(wrapRight-S(211));ImGui::TextColored(AccentText,"%d%%",volume);
    ImGui::SameLine(wrapRight-S(120));
    if(Button("试听",Size(120,46)))Sound(state,Cue::Apply);
}
void SettingsPage(ds::Shared* state) {
    using namespace ds;
    using nativeui::S;
    Section("面板反馈",true);
    bool animated=Read(state->panelMotion)!=0,sound=Read(state->panelSound)!=0;
    if(CheckBox("界面动效",animated)) {
        Set(state->panelMotion,animated);
        Sound(state,animated?Cue::Enable:Cue::Disable);
    }
    ImGui::SameLine(wrapRight*.5f);
    if(CheckBox("操作音效",sound))SetSound(state,sound);
    Gap(3);
    ImGui::BeginDisabled(!sound);
    Volume(state);
    ImGui::EndDisabled();
    Note(MutedText,"%s","音量只影响面板。点击右上角的扬声器可快速静音。");
    Section("连接");
    Toggle(state,"连接失败自动重试",AutoRetry);
    Detail(MutedText,"%s","购买或保存失败时在后台自动重试。关闭后恢复游戏的重试提示。");
    if(const LONG pending=Read(state->syncPending);pending>0)Detail(AccentText,"后台等待重试 %ld 项。",pending);
    RowEnd();
    Section("快捷键");
    KeyLine("F2","显示或隐藏面板。面板关闭后，已开启的功能继续生效。");
    KeyLine("F8","关闭全部游戏功能，保留面板偏好。");
    Section("设置保存");
    Note(MutedText,"%s","开关和参数自动保存在修改器目录的 trainer.ini。游戏重启后重新运行启动器，设置会自动恢复。");
    if(Read(state->preferencesError))Note(BadText,"%s","设置保存失败，请检查修改器目录的写入权限。");
}

constexpr LONG CombatFeatures=ds::God|ds::NoCooldown|ds::Damage|ds::InfiniteDash|ds::InfiniteJump;
constexpr LONG IncomeFeatures=ds::Gold|ds::Reward|ds::Diamond|ds::RunePowder;
constexpr LONG CapacityFeatures=ds::ArtifactCapacity|ds::SkillCapacity|ds::BuffCapacity|ds::ArtifactInventoryCapacity|ds::SkillInventoryCapacity;
constexpr LONG UnlockFeatures=ds::Characters|ds::Skins|ds::Weapons|ds::Pets|ds::Sin;
constexpr LONG RuneFeatures=ds::RuneMaximum|ds::ChallengeRate|ds::ChallengeQuantity;
constexpr LONG ConnectionFeatures=ds::AutoRetry;
// Every feature appears in exactly one category, so the counts add up.
static_assert((CombatFeatures|IncomeFeatures|CapacityFeatures|UnlockFeatures|RuneFeatures|ConnectionFeatures)==ds::All);
static_assert(std::popcount(unsigned(CombatFeatures))+std::popcount(unsigned(IncomeFeatures))+std::popcount(unsigned(CapacityFeatures))+
    std::popcount(unsigned(UnlockFeatures))+std::popcount(unsigned(RuneFeatures))+std::popcount(unsigned(ConnectionFeatures))==
    std::popcount(unsigned(ds::All)));
struct PanelPage {const char* name;const char* note;LONG features;bool risk;void (*draw)(ds::Shared*);};
const PanelPage Pages[]={
    {"战斗与移动","开关立即生效，关闭面板后继续保持；伤害倍率 0.1–1000 倍。",CombatFeatures,false,CombatPage},
    {"收益倍率","各倍率独立设置，范围 0.1–1000 倍，花费不受影响。",IncomeFeatures,false,IncomePage},
    {"装备与背包","每项可设 6–50 格。使用扩容存档时，请先注入再继续游戏。",CapacityFeatures,false,CapacityPage},
    {"角色与解锁","临时解锁可随时关闭恢复；一键解锁会永久写入存档。",UnlockFeatures,false,UnlockPage},
    {"符文调整","只影响之后的重铸、精炼和挑战模式掉落。",RuneFeatures,false,RunePage},
    {"货币编辑","选择货币并输入目标余额，点击应用后写入存档。",0,true,WalletPage},
    {"连接与设置","界面动效、操作音效、联网重试和快捷键。",ConnectionFeatures,false,SettingsPage},
};
constexpr int PageCount=int(std::size(Pages));

static_assert(PageCount==int(nativeui::Icon::Sound));
void Speaker(ds::Shared* state,ImVec2 size) {
    using namespace nativeui;
    const ImVec2 a=ImGui::GetCursorScreenPos(),b(a.x+size.x,a.y+size.y);
    bool enabled=ds::Read(state->panelSound)!=0;
    if(ImGui::InvisibleButton("##panel-sound",size,ImGuiButtonFlags_EnableNav)) {
        enabled=!enabled;
        SetSound(state,enabled);
    }
    const float held=motion.Press();
    ButtonFace(a,b,false,motion.Hover(),held);
    const float mid=a.y+size.y*.5f+held*S(2);
    Glyph(enabled?Icon::Sound:Icon::Mute,{a.x+S(30),mid},S(26),
        enabled?IM_COL32(249,206,106,255):IM_COL32(211,207,206,255),IM_COL32(255,244,208,255));
    char level[24];
    std::snprintf(level,sizeof(level),"音效 %d%%",std::clamp(int(ds::Read(state->panelVolume)),1,100));
    const char* label=enabled?level:"已静音";
    if(enabled && motion.cueAge<.28f) {
        const float t=Ease(motion.cueAge,.28f);
        ImGui::GetWindowDrawList()->AddCircle({a.x+S(30),mid},S(13+9*t),ImGui::GetColorU32(IM_COL32(255,216,137,int(230*(1-t)))),0,S(2));
    }
    Text({a.x+S(51),mid-S(13)},label,S(26),enabled?IM_COL32(255,224,150,255):IM_COL32(225,222,223,255));
    if(ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
        ImGui::SetTooltip("%s",enabled?"点击关闭面板音效":"点击开启面板音效");
}
void Banner(ds::Shared* state,bool& open) {
    using namespace nativeui;
    const ImVec2 a=ImGui::GetCursorScreenPos();
    const float width=ImGui::GetContentRegionAvail().x;
    const float mid=a.y+S(30);
    auto* draw=ImGui::GetWindowDrawList();
    const auto warm=ImGui::GetColorU32(IM_COL32(144,81,25,94));
    const auto clear=ImGui::GetColorU32(IM_COL32(113,78,36,0));
    draw->AddRectFilledMultiColor(a,{a.x+width*.6f,a.y+S(60)},warm,clear,clear,warm);
    Hearth({a.x+S(35),mid});
    Text({a.x+S(75),mid-S(22)},"冒险设置",S(44),IM_COL32(255,237,196,255));
    const float start=a.x+S(270),end=a.x+width-S(365);
    if(end>start) {
        const float center=(start+end)*.5f;
        const ImU32 gold=ImGui::GetColorU32(IM_COL32(180,145,82,132));
        draw->AddRectFilledMultiColor({start,mid},{center-S(16),mid+S(2)},clear,gold,gold,clear);
        draw->AddRectFilledMultiColor({center+S(16),mid},{end,mid+S(2)},gold,clear,clear,gold);
        Diamond({center,mid+S(1)},S(7),IM_COL32(180,142,75,255));
        Diamond({center,mid+S(1)},S(3),IM_COL32(255,227,165,255));
    }
    ImGui::SetCursorScreenPos({a.x+width-S(337),a.y+S(3)});
    Speaker(state,Size(183,54));
    ImGui::SameLine(0,S(12));
    if(Button("返回  F2",Size(142,54)))open=false;
    ImGui::SetCursorScreenPos({a.x,a.y+S(Compact()?74.f:80.f)});
}

void Navigation(ds::Shared* state,int& page) {
    using namespace nativeui;
    // Register hit areas first. The old button loses its selected color in
    // the very same frame that the next page becomes active.
    const ImVec2 start=ImGui::GetCursorScreenPos(),size=Size(238,60);
    const float pitch=S(70);
    float hot[PageCount]{},held[PageCount]{};
    bool focus[PageCount]{};
    for(int i=0;i<PageCount;++i) {
        ImGui::SetCursorScreenPos({start.x+S(10),start.y+i*pitch});
        if(ImGui::InvisibleButton(Pages[i].name,size,ImGuiButtonFlags_EnableNav) && page!=i) {
            page=i;Sound(state,Cue::Page);
        }
        hot[i]=motion.Hover();held[i]=motion.Press();
        focus[i]=ImGui::IsItemFocused() && ImGui::GetIO().NavVisible;
    }
    motion.Select(page);
    auto* draw=ImGui::GetWindowDrawList();
    for(int i=0;i<PageCount;++i) {
        const bool active=page==i;
        const int count=EnabledCount(state,Pages[i].features);
        const ImVec2 a(start.x+S(10),start.y+i*pitch),b(a.x+size.x,a.y+size.y);
        const float mid=a.y+size.y*.5f+S(held[i]*2);
        ButtonFace(a,b,active,hot[i],held[i],focus[i]);
        const float nudge=motion.enabled?S(3*hot[i]):0;
        Glyph(Icon(i),{a.x+S(28)+nudge,mid},S(28),
            active?IM_COL32(70,43,21,255):IM_COL32(192,187,174,255),
            active?IM_COL32(135,77,32,255):IM_COL32(255,222,148,255));
        const float fontSize=S(27);
        const ImVec2 at(a.x+S(51)+nudge,mid-fontSize*.5f);
        if(active)draw->AddText(ImGui::GetFont(),fontSize,at,ImGui::GetColorU32(IM_COL32(40,28,13,255)),Pages[i].name);
        else Text(at,Pages[i].name,fontSize,IM_COL32(242,240,236,255));
        if(count>0) {
            char digits[8];std::snprintf(digits,sizeof(digits),"%d",count);
            const float numberSize=S(22),side=S(28);
            const ImVec2 number=ImGui::GetFont()->CalcTextSizeA(numberSize,FLT_MAX,0,digits);
            const ImVec2 p(b.x-S(14)-side,mid-side*.5f),q(p.x+side,p.y+side);
            draw->AddRectFilled(p,q,ImGui::GetColorU32(IM_COL32(26,24,31,233)));
            draw->AddRect(p,q,ImGui::GetColorU32(IM_COL32(195,155,87,255)),0,S(1));
            draw->AddText(ImGui::GetFont(),numberSize,{p.x+(side-number.x)*.5f,mid-number.y*.5f},
                ImGui::GetColorU32(IM_COL32(255,220,130,255)),digits);
        }
    }
    const float y=start.y+size.y*.5f+pitch*motion.marker;
    draw->AddRectFilled({start.x,y-S(17)},{start.x+S(4),y+S(17)},ImGui::GetColorU32(IM_COL32(255,200,86,255)));
}
void PageHeader(ds::Shared* state,const PanelPage& page) {
    using namespace nativeui;
    const ImVec2 at=ImGui::GetCursorScreenPos();
    const float right=at.x+ImGui::GetContentRegionAvail().x;
    ImGui::PushFont(nullptr,S(32));ImGui::TextUnformatted(page.name);
    const float titleHeight=ImGui::GetTextLineHeight();ImGui::PopFont();
    auto* draw=ImGui::GetWindowDrawList();
    if(page.features) {
        char text[32];
        const int enabled=EnabledCount(state,page.features),total=std::popcount(unsigned(page.features));
        if(page.features==ConnectionFeatures)std::snprintf(text,sizeof(text),"%s",enabled?"自动重试已开启":"自动重试已关闭");
        else std::snprintf(text,sizeof(text),"已开启 %d / %d",enabled,total);
        const float size=DetailSize(),mid=at.y+titleHeight*.54f;
        const ImVec2 extent=ImGui::GetFont()->CalcTextSizeA(size,FLT_MAX,0,text);
        const float left=right-extent.x;
        draw->AddText(ImGui::GetFont(),size,{left,mid-extent.y*.5f},ImGui::GetColorU32(AccentText),text);
        for(int i=0;i<total;++i) {
            const float x=left-S(10+float(total-i)*14);
            draw->AddRectFilled({x,mid-S(6)},{x+S(9),mid+S(6)},ImGui::GetColorU32(
                i<enabled?IM_COL32(239,185,73,255):IM_COL32(81,81,99,255)));
        }
    }
    Note(MutedText,"%s",page.note);
    ImGui::Separator();
    const float y=ImGui::GetItemRectMin().y;
    const float t=Ease(motion.pageAge,.27f);
    const float x=at.x+std::min(S(122),right-at.x)*t;
    draw->AddRectFilled({at.x,y-S(1)},{x,y+S(1)},ImGui::GetColorU32(IM_COL32(241,189,85,255)));
    if(t<1)Diamond({x,y},S(5),IM_COL32(255,241,161,255));
}
void RiskNotice() {
    using namespace nativeui;
    const char* warning="直接编辑货币可能造成账号封禁，请谨慎使用。";
    const float padding=S(14),wrap=ImGui::GetContentRegionAvail().x-padding*2;
    const float height=padding*2+ImGui::GetTextLineHeight()+ImGui::GetStyle().ItemSpacing.y+ImGui::CalcTextSize(warning,nullptr,false,wrap).y;
    ImGui::PushStyleColor(ImGuiCol_ChildBg,ImVec4(.24f,.065f,.04f,1));
    ImGui::PushStyleColor(ImGuiCol_Border,ImVec4(1,.46f,.16f,1));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,ImVec2(padding,padding));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding,S(8));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize,S(2));
    ImGui::BeginChild("WalletRisk",ImVec2(0,height),ImGuiChildFlags_Borders,ImGuiWindowFlags_NoScrollbar);
    ImGui::TextColored(ImVec4(1,.65f,.22f,1),"账号封禁风险");
    ImGui::PushStyleColor(ImGuiCol_Text,ImVec4(1,.9f,.76f,1));
    ImGui::TextWrapped("%s",warning);
    ImGui::PopStyleColor();ImGui::EndChild();
    ImGui::PopStyleVar(3);ImGui::PopStyleColor(2);
}
// Footer text beside the F8 button: total enabled switches, or a save error.
void FooterStatus(ds::Shared* state,float height) {
    char buffer[96];const char* text=buffer;ImVec4 color=MutedText;
    if(ds::Read(state->preferencesError)) {text="设置保存失败，请检查修改器目录的写入权限。";color=WarnText;}
    else std::snprintf(buffer,sizeof(buffer),"已开启 %d 项游戏功能，数值输入后按回车应用",EnabledCount(state,ds::All));
    const ImVec2 at=ImGui::GetCursorScreenPos();
    const float wrap=std::max(1.0f,ImGui::GetContentRegionAvail().x),size=DetailSize();
    const ImVec2 extent=ImGui::GetFont()->CalcTextSizeA(size,FLT_MAX,wrap,text);
    ImGui::GetWindowDrawList()->AddText(ImGui::GetFont(),size,ImVec2(at.x,at.y+(height-extent.y)*.5f),ImGui::GetColorU32(color),text,nullptr,wrap);
}

}
namespace ds {
void DrawPanel(Shared* state) {
    using namespace nativeui;
    auto& io=ImGui::GetIO();
    if(io.DisplaySize.x<1 || io.DisplaySize.y<1)return;
    scale=std::min({std::clamp(io.DisplaySize.y/1080.0f,.8f,1.65f),io.DisplaySize.x/1000,io.DisplaySize.y/780});
    const ImVec2 size(std::min(S(1120),io.DisplaySize.x-S(32)),std::min(S(870),io.DisplaySize.y-S(40)));
    const bool resized=panelScreen.x!=io.DisplaySize.x||panelScreen.y!=io.DisplaySize.y;
    panelScreen=io.DisplaySize;
    motion.StartFrame(Read(state->panelMotion)!=0);
    const float opening=Ease(motion.age,.20f);
    ImGui::SetNextWindowPos(ImVec2((io.DisplaySize.x-size.x)*.5f,(io.DisplaySize.y-size.y)*.5f),resized?ImGuiCond_Always:ImGuiCond_FirstUseEver);
    ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0,0),io.DisplaySize,IM_COL32(2,3,10,int(120*opening)));
    ImGui::SetNextWindowSize(size,ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha,.35f+.65f*opening);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,Size(26,Compact()?20.f:22.f));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,Size(9,8));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,Size(14,Compact()?9.f:12.f));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemInnerSpacing,Size(9,5));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize,0);
    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize,S(14));
    ImGui::PushFont(nullptr,S(30));
    bool open=true;
    if(ImGui::Begin("DUNGEON SLASHER  |  F2##trainer",nullptr,ImGuiWindowFlags_NoCollapse|ImGuiWindowFlags_NoResize|ImGuiWindowFlags_NoTitleBar|ImGuiWindowFlags_NoScrollbar|ImGuiWindowFlags_NoBackground)) {
        const ImVec2 a=ImGui::GetWindowPos(),b(a.x+size.x,a.y+size.y);
        auto* draw=ImGui::GetWindowDrawList();
        Image(SlotBold,a,b,IM_COL32(246,229,215,255));
        const float inset=S(10);
        const auto top=ImGui::GetColorU32(IM_COL32(31,32,45,255)),bottom=ImGui::GetColorU32(IM_COL32(21,22,31,255));
        draw->AddRectFilledMultiColor({a.x+inset,a.y+inset},{b.x-inset,b.y-inset},top,top,bottom,bottom);
        draw->AddRect({a.x+inset,a.y+inset},{b.x-inset,b.y-inset},ImGui::GetColorU32(IM_COL32(139,115,82,190)),0,S(2));
        Corners(a,b);
        ResultSound(state,unlockPending,state->unlockStatus);
        ResultSound(state,walletPending,state->walletStatus);
        Banner(state,open);
        auto* storage=ImGui::GetStateStorage();
        const ImGuiID pageKey=ImGui::GetID("Page");
        int page=std::clamp(storage->GetInt(pageKey,0),0,PageCount-1);
        const ImVec2 nav=ImGui::GetCursorScreenPos();
        const float navHeight=ImGui::GetContentRegionAvail().y;
        draw->AddRectFilled({nav.x+S(260),nav.y},{nav.x+S(262),nav.y+navHeight},ImGui::GetColorU32(IM_COL32(80,79,92,176)));
        ImGui::BeginChild("Navigation",ImVec2(S(262),navHeight-S(4)),ImGuiChildFlags_None,ImGuiWindowFlags_NoScrollbar);
        Navigation(state,page);
        ImGui::EndChild();ImGui::SameLine(0,S(20));
        storage->SetInt(pageKey,page);
        const PanelPage& current=Pages[page];
        ImGui::BeginGroup();
        // Fade in content without moving its hit boxes, and keep
        // each page's scroll and active controls separate.
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha,ImGui::GetStyle().Alpha*(.46f+.54f*Ease(motion.pageAge,.15f)));
        PageHeader(state,current);
        if(current.risk)RiskNotice();
        ImGui::PushID(page);
        ImGui::BeginChild("FeatureContent",ImVec2(0,-S(Compact()?76.f:82.f)));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,Size(14,Compact()?3.f:4.f));
        wrapRight=ImGui::GetWindowWidth()-ImGui::GetStyle().ScrollbarSize;
        valueColumn=wrapRight-UnitWidth()-ImGui::GetStyle().ItemInnerSpacing.x-ValueWidth();
        current.draw(state);
        wrapRight=0;
        ImGui::PopStyleVar();
        ImGui::EndChild();ImGui::PopID();ImGui::PopStyleVar();
        ImGui::Separator();
        if(Button("全部关闭  F8",Size(220,52))) {
            const bool active=Read(state->enabled)!=0;
            Disable(state);
            Sound(state,active?Cue::Disable:Cue::Tick);
        }
        ImGui::SameLine();FooterStatus(state,S(52));
        ImGui::EndGroup();
    }
    ImGui::End();ImGui::PopFont();ImGui::PopStyleVar(7);
    if(!open)Set(state->panelVisible,0);
}
bool InstallOverlay(Shared* state,panel::SoundSink sound) {
    control=state;soundSink=sound;
    WNDCLASSW cls{}; cls.hInstance = GetModuleHandleW(nullptr); cls.lpfnWndProc = DefWindowProcW;
    cls.lpszClassName = L"DungeonSlasherTrainer.D3D11Probe";
    ATOM atom = RegisterClassW(&cls);
    if (!atom) return false;
    HWND dummy = CreateWindowExW(0,cls.lpszClassName,L"",WS_OVERLAPPED,0,0,64,64,nullptr,nullptr,cls.hInstance,nullptr);
    DXGI_SWAP_CHAIN_DESC desc{}; desc.BufferCount=1; desc.BufferDesc.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.BufferUsage=DXGI_USAGE_RENDER_TARGET_OUTPUT; desc.OutputWindow=dummy; desc.SampleDesc.Count=1; desc.Windowed=TRUE;
    ComPtr<IDXGISwapChain> chain; ComPtr<ID3D11Device> probeDevice;
    HRESULT result = dummy ? D3D11CreateDeviceAndSwapChain(nullptr,D3D_DRIVER_TYPE_HARDWARE,nullptr,0,nullptr,0,D3D11_SDK_VERSION,&desc,&chain,&probeDevice,nullptr,nullptr) : E_FAIL;
    if (FAILED(result) && dummy) result = D3D11CreateDeviceAndSwapChain(nullptr,D3D_DRIVER_TYPE_WARP,nullptr,0,nullptr,0,D3D11_SDK_VERSION,&desc,&chain,&probeDevice,nullptr,nullptr);
    if (SUCCEEDED(result)) {
        void** table = *reinterpret_cast<void***>(chain.Get()); presentAddress=table[8]; resizeAddress=table[13];
        bool created = MH_CreateHook(presentAddress,reinterpret_cast<void*>(&OnPresent),reinterpret_cast<void**>(&originalPresent)) == MH_OK;
        if (created && MH_CreateHook(resizeAddress,reinterpret_cast<void*>(&OnResize),reinterpret_cast<void**>(&originalResize)) == MH_OK &&
            MH_QueueEnableHook(presentAddress)==MH_OK && MH_QueueEnableHook(resizeAddress)==MH_OK) {
            ComPtr<IDXGISwapChain1> modern;
            if(SUCCEEDED(chain.As(&modern))) {
                auto* modernTable=*reinterpret_cast<void***>(modern.Get());
                void* address=modernTable[22];
                if(MH_CreateHook(address,reinterpret_cast<void*>(&OnPresent1),reinterpret_cast<void**>(&originalPresent1))==MH_OK) {
                    if(MH_QueueEnableHook(address)==MH_OK)present1Address=address;
                    else MH_RemoveHook(address);
                }
            }
            Set(state->overlayState,1);
        } else { if (created) MH_RemoveHook(presentAddress); MH_RemoveHook(resizeAddress); result=E_FAIL; }
    }
    chain.Reset(); probeDevice.Reset(); if(dummy)DestroyWindow(dummy); UnregisterClassW(cls.lpszClassName,cls.hInstance);
    return SUCCEEDED(result);
}
void RemoveOverlayHooks() {
    if(presentAddress) { MH_DisableHook(presentAddress); MH_RemoveHook(presentAddress); }
    if(resizeAddress) { MH_DisableHook(resizeAddress); MH_RemoveHook(resizeAddress); }
    if(present1Address) { MH_DisableHook(present1Address); MH_RemoveHook(present1Address); }
    std::lock_guard lock(mutex); Cleanup(); control=nullptr;soundSink=nullptr; presentAddress=nullptr; resizeAddress=nullptr;present1Address=nullptr;
}
}
