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
    RestoreClip(); wasVisible=false;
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
    style.Colors[ImGuiCol_Border] = ImVec4(.72f,.70f,.65f,1);
    style.Colors[ImGuiCol_CheckMark] = ImVec4(.95f,.80f,.40f,1);
    style.Colors[ImGuiCol_FrameBg] = ImVec4(.08f,.07f,.10f,1);
    style.Colors[ImGuiCol_FrameBgHovered] = ImVec4(.24f,.20f,.12f,1);
    style.Colors[ImGuiCol_FrameBgActive] = ImVec4(.34f,.27f,.12f,1);
    style.Colors[ImGuiCol_Button] = ImVec4(.09f,.08f,.10f,1);
    style.Colors[ImGuiCol_ButtonHovered] = ImVec4(.32f,.26f,.13f,1);
    style.Colors[ImGuiCol_ButtonActive] = ImVec4(.44f,.34f,.14f,1);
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
    if (!Connected()) { if (control) ds::Set(control->panelVisible, 0); input.clear(); RestoreClip(); wasVisible=false; return; }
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
    if ((GetAsyncKeyState(VK_F8)&0x8000) && GetForegroundWindow() == gameWindow) ds::Disable(control);
    if (!Visible()) { input.clear(); RestoreClip(); wasVisible=false; return; }
    if (!target && !MakeTarget(chain)) return;
    if (!wasVisible) {
        // Key-up messages while hidden do not enter the backend. Discard old
        // mouse/key state when reopening, so no button remains stuck down.
        auto& io=ImGui::GetIO();io.ClearEventsQueue();io.ClearInputKeys();io.ClearInputMouse();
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
const ImVec4 MutedText(.72f,.70f,.65f,1);
const ImVec4 AccentText(.98f,.82f,.42f,1);
const ImVec4 GoodText(.60f,.88f,.52f,1);
const ImVec4 WarnText(1,.71f,.33f,1);
const ImVec4 BadText(1,.47f,.40f,1);
constexpr ImGuiInputTextFlags ApplyOnEnter=ImGuiInputTextFlags_EnterReturnsTrue;
// Window-local right edge for wrapped text (0: the window's own edge) and x of
// the value inputs. Inside the scrolling list both leave room for a scrollbar,
// so the layout does not shift or overflow when the scrollbar appears.
float wrapRight=0,valueColumn=0;

float DetailSize() {return nativeui::S(21);}
float LabelIndent() {return ImGui::GetFrameHeight()+ImGui::GetStyle().ItemInnerSpacing.x;}
float ValueWidth() {return nativeui::S(200);}
float UnitWidth() {return nativeui::S(34);}
void Gap(float height) {ImGui::Dummy(ImVec2(0,nativeui::S(height)));}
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
    if(!first)Gap(10);
    const ImVec2 at=ImGui::GetCursorScreenPos();
    const float right=at.x+ImGui::GetContentRegionAvail().x;
    ImGui::PushFont(nullptr,nativeui::S(24));
    ImGui::TextColored(AccentText,"%s",title);
    const float end=at.x+ImGui::CalcTextSize(title).x+nativeui::S(12),middle=at.y+ImGui::GetTextLineHeight()*.5f;
    ImGui::PopFont();
    if(right>end)ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(end,middle-nativeui::S(1)),ImVec2(right,middle+nativeui::S(1)),IM_COL32(176,150,96,110));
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
bool Toggle(ds::Shared* state,const char* label,ds::Feature feature) {
    bool on=(ds::Read(state->enabled)&feature)!=0;
    bool available=(ds::Read(state->available)&feature)!=0;
    ImGui::BeginDisabled(!available);
    const ImVec2 at=ImGui::GetCursorScreenPos();
    const float side=ImGui::GetFrameHeight();
    const ImVec2 end(at.x+side,at.y+side);
    const ImVec4 transparent(0,0,0,0);
    ImGui::PushStyleColor(ImGuiCol_FrameBg,transparent);
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered,transparent);
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive,transparent);
    ImGui::PushStyleColor(ImGuiCol_CheckMark,transparent);
    ImGui::PushStyleColor(ImGuiCol_CheckboxSelectedBg,transparent);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize,0);
    if(ImGui::Checkbox(label,&on))ds::SetFeature(state,feature,on);
    ImGui::PopStyleVar();ImGui::PopStyleColor(5);
    if(ImGui::IsItemVisible()) {
        nativeui::Image(nativeui::Slot,at,end);
        if(ImGui::IsItemHovered())
            ImGui::GetWindowDrawList()->AddRect(at,end,ImGui::GetColorU32(ImGuiCol_CheckMark),0,nativeui::S(2));
        const float padding=nativeui::S(6);
        if(on)nativeui::Image(nativeui::Check,ImVec2(at.x+padding,at.y+padding),ImVec2(end.x-padding,end.y-padding));
    }
    ImGui::EndDisabled();
    return on;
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
        ds::Set(field,ds::NormalizeMultiplier(int(std::lround(std::clamp(value,.1f,1000.0f)*1000))));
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
    if(ImGui::InputInt("##slots",&count,1,5,ApplyOnEnter))ds::Set(value,std::clamp(count,6,50));
    EndValue(on,"格");ImGui::PopID();
    Usage(verb,ds::Read(occupied),ds::Read(allowed));
    CapacityStatus(ds::Read(status));RowEnd();
}
// A labelled value below a switch, e.g. one of the two drop chances.
void SubValue(const char* label,volatile LONG& field,bool active) {
    ImGui::Indent(LabelIndent());ImGui::AlignTextToFramePadding();
    ImGui::TextColored(active?ImGui::GetStyleColorVec4(ImGuiCol_Text):MutedText,"%s",label);
    ImGui::Unindent(LabelIndent());
    ImGui::PushID(label);BeginValue(active);
    float value=ds::Read(field)/100.0f;
    if(ImGui::InputFloat("##chance",&value,1,10,"%.2f",ApplyOnEnter)&&std::isfinite(value))
        ds::Set(field,LONG(std::lround(std::clamp(value,0.0f,100.0f)*100)));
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
    if(nativeui::Button("一键永久解锁技能和圣物",nativeui::Size(400,54),true))RequestUnlockAll(state);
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
    if(ImGui::InputInt("##points",&points,1,10,ApplyOnEnter))Set(state->sinPoints,std::clamp(points,0,MaxSinPoints));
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
    SubValue("普通怪掉落率",state->challengeNormalChance,rate);
    SubValue("首领掉落率",state->challengeBossChance,rate);
    RowEnd();
    const bool quantity=Toggle(state,"增加符文掉落数量",ChallengeQuantity);
    ImGui::PushID("quantity");BeginValue(quantity);
    int count=Read(state->challengeQuantity);
    if(ImGui::InputInt("##count",&count,1,5,ApplyOnEnter))Set(state->challengeQuantity,std::clamp(count,1,MaxChallengeQuantity));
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
            if(ImGui::Selectable(Wallets[i].label,i==selected)){Set(state->walletSelection,i);selected=i;}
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
        Set(state->walletTargets[selected],LONG(std::clamp<int64_t>(wanted,0,INT_MAX)));
    ImGui::Indent(field);
    Note(MutedText,"%s","范围 0–2,147,483,647，输入后按回车确认。");
    Gap(6);
    const LONG status=Read(state->walletStatus);
    ImGui::BeginDisabled(status==1||status==2);
    if(nativeui::Button("应用货币余额",nativeui::Size(330,56),true))RequestWallet(state);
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
void SettingsPage(ds::Shared* state) {
    using namespace ds;
    Section("连接",true);
    Toggle(state,"连接失败自动重试",AutoRetry);
    Detail(MutedText,"%s","购买、保存等联网操作失败或超时时在后台自动重试，不再反复弹窗；关闭后恢复游戏的重试提示。");
    if(const LONG pending=Read(state->syncPending);pending>0)Detail(AccentText,"后台等待重试 %ld 项。",pending);
    RowEnd();
    Section("快捷键");
    KeyLine("F2","显示或隐藏面板。面板关闭后，已开启的功能继续生效。");
    KeyLine("F8","立即关闭全部功能。");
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
    {"连接与设置","联网自动重试、快捷键和设置保存。",ConnectionFeatures,false,SettingsPage},
};
constexpr int PageCount=int(std::size(Pages));

// Sidebar entry: native button art, left-aligned name and a count of the
// category's enabled switches.
bool NavButton(const char* label,ImVec2 size,bool selected,int count) {
    using namespace nativeui;
    const ImVec2 a=ImGui::GetCursorScreenPos(),b(a.x+size.x,a.y+size.y);
    const bool clicked=ImGui::InvisibleButton(label,size);
    const bool hovered=ImGui::IsItemHovered(),held=ImGui::IsItemActive();
    auto* draw=ImGui::GetWindowDrawList();
    Image(selected?Gold:Gray,a,b,hovered?IM_COL32_WHITE:IM_COL32(220,220,220,255));
    if(held)draw->AddRectFilled(a,b,IM_COL32(0,0,0,38));
    else if(hovered)draw->AddRectFilled(a,b,IM_COL32(255,255,255,20));
    const float fontSize=S(28);
    const ImVec2 text=ImGui::GetFont()->CalcTextSizeA(fontSize,FLT_MAX,0,label);
    Text(ImVec2(a.x+S(14),a.y+(size.y-text.y)*.5f),label,fontSize);
    if(count>0) {
        char digits[8];std::snprintf(digits,sizeof(digits),"%d",count);
        const float numberSize=S(20),height=S(26);
        const ImVec2 number=ImGui::GetFont()->CalcTextSizeA(numberSize,FLT_MAX,0,digits);
        const float width=std::max(height,number.x+S(12));
        const ImVec2 p(b.x-S(10)-width,a.y+(size.y-height)*.5f),q(p.x+width,p.y+height);
        draw->AddRectFilled(p,q,IM_COL32(28,25,32,235));
        draw->AddRect(p,q,IM_COL32(232,190,90,255),0,0,S(2));
        draw->AddText(ImGui::GetFont(),numberSize,ImVec2(p.x+(width-number.x)*.5f,p.y+(height-number.y)*.5f),IM_COL32(255,220,120,255),digits);
    }
    return clicked;
}
void PageHeader(ds::Shared* state,const PanelPage& page) {
    using namespace nativeui;
    const ImVec2 at=ImGui::GetCursorScreenPos();
    const float right=at.x+ImGui::GetContentRegionAvail().x;
    ImGui::PushFont(nullptr,S(28));ImGui::TextUnformatted(page.name);
    const float titleHeight=ImGui::GetTextLineHeight();ImGui::PopFont();
    if(page.features) {
        char text[32];
        std::snprintf(text,sizeof(text),"已开启 %d / %d",EnabledCount(state,page.features),std::popcount(unsigned(page.features)));
        const float size=DetailSize();
        const ImVec2 extent=ImGui::GetFont()->CalcTextSizeA(size,FLT_MAX,0,text);
        ImGui::GetWindowDrawList()->AddText(ImGui::GetFont(),size,ImVec2(right-extent.x,at.y+titleHeight-extent.y),ImGui::GetColorU32(AccentText),text);
    }
    Note(MutedText,"%s",page.note);
    ImGui::Separator();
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
    else std::snprintf(buffer,sizeof(buffer),"已开启 %d 项功能，数值输入后按回车应用",EnabledCount(state,ds::All));
    const ImVec2 at=ImGui::GetCursorScreenPos();
    const float wrap=std::max(1.0f,ImGui::GetContentRegionAvail().x),size=DetailSize();
    const ImVec2 extent=ImGui::GetFont()->CalcTextSizeA(size,FLT_MAX,wrap,text);
    ImGui::GetWindowDrawList()->AddText(ImGui::GetFont(),size,ImVec2(at.x,at.y+(height-extent.y)*.5f),ImGui::GetColorU32(color),text,nullptr,wrap);
}

}
namespace ds {
void DrawPanel(Shared* state) {
    using namespace nativeui;
    auto& io=ImGui::GetIO();scale=std::clamp(io.DisplaySize.y/1080.0f,.8f,1.65f);
    const ImVec2 size(std::min(S(1080),io.DisplaySize.x-S(32)),std::min(S(840),io.DisplaySize.y-S(40)));
    const bool resized=panelScreen.x!=io.DisplaySize.x||panelScreen.y!=io.DisplaySize.y;
    panelScreen=io.DisplaySize;
    ImGui::SetNextWindowPos(ImVec2((io.DisplaySize.x-size.x)*.5f,(io.DisplaySize.y-size.y)*.5f),resized?ImGuiCond_Always:ImGuiCond_FirstUseEver);
    ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0,0),io.DisplaySize,IM_COL32(0,0,0,115));
    ImGui::SetNextWindowSize(size,ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,Size(26,22));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,Size(9,8));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,Size(14,14));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize,0);
    ImGui::PushFont(nullptr,S(30));
    bool open=true;
    if(ImGui::Begin("DUNGEON SLASHER  |  F2##trainer",nullptr,ImGuiWindowFlags_NoCollapse|ImGuiWindowFlags_NoResize|ImGuiWindowFlags_NoTitleBar|ImGuiWindowFlags_NoScrollbar)) {
        Image(SlotBold,ImGui::GetWindowPos(),ImVec2(ImGui::GetWindowPos().x+size.x,ImGui::GetWindowPos().y+size.y));
        Corners(ImGui::GetWindowPos(),ImVec2(ImGui::GetWindowPos().x+size.x,ImGui::GetWindowPos().y+size.y));
        const ImVec2 heading=ImGui::GetCursorScreenPos();
        const float width=ImGui::GetContentRegionAvail().x;
        auto* draw=ImGui::GetWindowDrawList();
        draw->AddRectFilledMultiColor(heading,ImVec2(heading.x+width,heading.y+S(70)),
            IM_COL32(167,119,30,170),IM_COL32(45,43,52,0),IM_COL32(45,43,52,0),IM_COL32(167,119,30,100));
        Text(ImVec2(heading.x+S(18),heading.y+S(7)),"冒险设置",S(44));
        ImGui::SetCursorPosX(ImGui::GetWindowWidth()-S(164));
        if(Button("返回  F2",Size(138,54)))open=false;
        ImGui::SetCursorScreenPos(ImVec2(heading.x,heading.y+S(86)));
        int page=std::clamp(ImGui::GetStateStorage()->GetInt(ImGui::GetID("Page"),0),0,PageCount-1);
        ImGui::BeginChild("Navigation",ImVec2(S(216),ImGui::GetContentRegionAvail().y-S(6)),ImGuiChildFlags_None,ImGuiWindowFlags_NoScrollbar);
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,Size(14,12));
        for(int i=0;i<PageCount;++i) {
            ImGui::PushID(i);
            if(NavButton(Pages[i].name,Size(204,58),page==i,EnabledCount(state,Pages[i].features)))page=i;
            ImGui::PopID();
        }
        ImGui::PopStyleVar();
        ImGui::EndChild();ImGui::SameLine();
        ImGui::GetStateStorage()->SetInt(ImGui::GetID("Page"),page);
        const PanelPage& current=Pages[page];
        ImGui::BeginGroup();
        PageHeader(state,current);
        if(current.risk)RiskNotice();
        ImGui::BeginChild("FeatureContent",ImVec2(0,-S(86)));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,Size(14,4));
        wrapRight=ImGui::GetWindowWidth()-ImGui::GetStyle().ScrollbarSize;
        valueColumn=wrapRight-UnitWidth()-ImGui::GetStyle().ItemInnerSpacing.x-ValueWidth();
        current.draw(state);
        wrapRight=0;
        ImGui::PopStyleVar();
        ImGui::EndChild();
        ImGui::Separator();
        if(Button("全部关闭  F8",Size(240,52)))Disable(state);
        ImGui::SameLine();FooterStatus(state,S(52));
        ImGui::EndGroup();
    }
    ImGui::End();ImGui::PopFont();ImGui::PopStyleVar(4);
    if(!open)Set(state->panelVisible,0);
}
bool InstallOverlay(Shared* state) {
    control = state;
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
    std::lock_guard lock(mutex); Cleanup(); control=nullptr; presentAddress=nullptr; resizeAddress=nullptr;present1Address=nullptr;
}
}
