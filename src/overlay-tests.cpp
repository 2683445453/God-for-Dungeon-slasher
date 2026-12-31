#include "overlay.h"
#include "MinHook.h"
#include "imgui.h"
#include "imgui_internal.h"
#include "vendor/imgui_impl_dx11.h"
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <vector>
#include <iterator>
#include <array>
using Microsoft::WRL::ComPtr;
namespace {
using ds::panel::Cue;
struct Feedback {Cue cue;int volume;};
std::vector<Feedback> sounds;
void RecordSound(Cue cue,int volume) {
    sounds.push_back({cue,volume});
}
void ExpectSound(Cue cue,int volume=35) {
    assert(sounds.size()==1 && sounds[0].cue==cue && sounds[0].volume==volume);
    sounds.clear();
}
void CheckSounds() {
    using namespace ds::panel;
    std::array<int16_t,MaxSamples> full{},quiet{};
    assert(!Samples(Cue::Silence,100,full) && !Samples(Cue(99),100,full));
    for(Cue cue:{Cue::Open,Cue::Close,Cue::Page,Cue::Enable,Cue::Disable,Cue::Tick,Cue::Apply,Cue::Alert}) {
        int count=Samples(cue,100,full);
        assert(count>SampleRate/50 && count<=MaxSamples);
        assert(Samples(cue,35,quiet)==count);
        int peak=0;
        for(int i=0;i<count;++i) {
            assert(quiet[i]==full[i]*35/100);
            peak=std::max(peak,std::abs(int(full[i])));
        }
        assert(peak>1000 && peak<32767);
        assert(!Samples(cue,0,quiet) && !Samples(cue,100,std::span(quiet).first(count-1)));
        assert(Samples(cue,200,quiet)==count && std::equal(quiet.begin(),quiet.begin()+count,full.begin()));
    }
    std::cout<<"PASS: eight embedded PCM cues, independent gain, mute, bounds and peak levels (no playback device)\n";
}
}

void OverlaySmokeTest() {
    CheckSounds();
    const wchar_t* name=L"DungeonSlasherTrainer.HiddenWARPTest";
    WNDCLASSW cls{};cls.hInstance=GetModuleHandleW(nullptr);cls.lpfnWndProc=DefWindowProcW;cls.lpszClassName=name;
    assert(RegisterClassW(&cls));RECT rect{0,0,960,760};AdjustWindowRect(&rect,WS_OVERLAPPEDWINDOW,FALSE);
    HWND window=CreateWindowExW(0,name,L"",WS_OVERLAPPEDWINDOW,0,0,rect.right-rect.left,rect.bottom-rect.top,nullptr,nullptr,cls.hInstance,nullptr);
    assert(window && !IsWindowVisible(window));
    DXGI_SWAP_CHAIN_DESC desc{};desc.OutputWindow=window;desc.BufferCount=1;desc.BufferDesc.Width=960;desc.BufferDesc.Height=760;
    desc.BufferDesc.Format=DXGI_FORMAT_R8G8B8A8_UNORM;desc.SampleDesc.Count=1;desc.Windowed=TRUE;
    desc.BufferUsage=DXGI_USAGE_RENDER_TARGET_OUTPUT;desc.SwapEffect=DXGI_SWAP_EFFECT_SEQUENTIAL;
    ComPtr<ID3D11Device> device;ComPtr<ID3D11DeviceContext> context;ComPtr<IDXGISwapChain> chain;
    assert(SUCCEEDED(D3D11CreateDeviceAndSwapChain(nullptr,D3D_DRIVER_TYPE_WARP,nullptr,0,nullptr,0,D3D11_SDK_VERSION,&desc,&chain,&device,nullptr,&context)));
    ds::Shared state{};state.state=ds::Ready;state.available=ds::All;state.clientHeartbeat=LONG(GetTickCount());
    state.panelSound=1;state.panelMotion=1;state.panelVolume=35;
    state.damageMultiplier=3500;state.goldMultiplier=5000;state.rewardMultiplier=10000;
    state.runePowderMultiplier=5000;state.diamondMultiplier=3000;
    state.sinPoints=73;
    state.unlockStatus=-1;state.unlockError=ds::UnlockSkillType;
    state.artifactSlots=50;state.artifactPhysicalSlots=7;state.artifactAllowed=6;
    state.inventorySlots=50;state.inventoryAllowed=50;state.skillSlots=50;state.skillAllowed=6;
    state.skillInventorySlots=50;state.skillInventoryAllowed=50;
    state.buffAllowed=6;state.buffEquipped=6;state.buffStatus=1;
    state.enabled=ds::God|ds::Damage|ds::Gold|ds::Skins|ds::Pets|ds::BuffCapacity;
    assert(MH_Initialize()==MH_OK && ds::InstallOverlay(&state,RecordSound) && MH_ApplyQueued()==MH_OK);
    assert(state.overlayState==1);state.panelCommand=2;
    ComPtr<ID3D11Texture2D> buffer;ComPtr<ID3D11RenderTargetView> target;
    assert(SUCCEEDED(chain->GetBuffer(0,IID_PPV_ARGS(&buffer))));assert(SUCCEEDED(device->CreateRenderTargetView(buffer.Get(),nullptr,&target)));
    ID3D11RenderTargetView* view=target.Get();context->OMSetRenderTargets(1,&view,nullptr);
    const float clear[]={.06f,.1f,.16f,1};context->ClearRenderTargetView(view,clear);
    assert(SUCCEEDED(chain->Present(0,0)) && state.overlayState==2 && state.panelVisible==1 && state.overlayFrames==1);
    state.clientHeartbeat=LONG(GetTickCount());assert(SUCCEEDED(chain->Present(0,0)) && state.overlayFrames==2);
    ComPtr<ID3D11RenderTargetView> restored;context->OMGetRenderTargets(1,&restored,nullptr);assert(restored.Get()==target.Get());restored.Reset();
    // Scroll the first category to its end in the actual rendered panel.
    // This remains a hidden WARP fixture, without desktop input.
    auto* panel=ImGui::FindWindowByName("DUNGEON SLASHER  |  F2##trainer");assert(panel && panel->DC.ChildWindows.Size==2);
    auto* common=panel->DC.ChildWindows[1];assert(panel->ScrollMax.y==0);
    ImGui::SetScrollY(common,common->ScrollMax.y);context->ClearRenderTargetView(view,clear);state.clientHeartbeat=LONG(GetTickCount());
    assert(SUCCEEDED(chain->Present(0,0))&&state.overlayFrames==3);
    D3D11_TEXTURE2D_DESC texture{};buffer->GetDesc(&texture);texture.Usage=D3D11_USAGE_STAGING;texture.BindFlags=0;texture.CPUAccessFlags=D3D11_CPU_ACCESS_READ;texture.MiscFlags=0;
    ComPtr<ID3D11Texture2D> staging;assert(SUCCEEDED(device->CreateTexture2D(&texture,nullptr,&staging)));context->CopyResource(staging.Get(),buffer.Get());
    D3D11_MAPPED_SUBRESOURCE pixels{};assert(SUCCEEDED(context->Map(staging.Get(),0,D3D11_MAP_READ,0,&pixels)));
    const unsigned width=texture.Width,height=texture.Height;std::vector<unsigned char> bitmap(width*height*4);size_t distinct=0;
    for(unsigned y=0;y<height;++y)for(unsigned x=0;x<width;++x) {
        auto* source=static_cast<unsigned char*>(pixels.pData)+y*pixels.RowPitch+x*4;size_t at=((height-y-1)*width+x)*4;
        bitmap[at]=source[2];bitmap[at+1]=source[1];bitmap[at+2]=source[0];bitmap[at+3]=255;
        if(source[0]>70 || source[1]>80 || source[2]>100)++distinct;
    }
    context->Unmap(staging.Get(),0);assert(distinct>1000);
    wchar_t executable[32768];GetModuleFileNameW(nullptr,executable,DWORD(std::size(executable)));
    auto file=std::filesystem::path(executable).parent_path()/L"panel-preview.bmp";
    BITMAPFILEHEADER header{};header.bfType=0x4d42;header.bfOffBits=sizeof(header)+sizeof(BITMAPINFOHEADER);header.bfSize=header.bfOffBits+DWORD(bitmap.size());
    BITMAPINFOHEADER info{};info.biSize=sizeof(info);info.biWidth=LONG(width);info.biHeight=LONG(height);info.biPlanes=1;info.biBitCount=32;info.biCompression=BI_RGB;
    std::ofstream out(file,std::ios::binary);out.write(reinterpret_cast<char*>(&header),sizeof(header));out.write(reinterpret_cast<char*>(&info),sizeof(info));out.write(reinterpret_cast<char*>(bitmap.data()),bitmap.size());assert(out.good());out.close();
    ExpectSound(Cue::Open);
    state.panelCommand=3;chain->Present(0,0);assert(state.panelVisible==0 && state.overlayFrames==3);
    ExpectSound(Cue::Close);
    state.panelCommand=1;state.clientHeartbeat=LONG(GetTickCount());chain->Present(0,0);assert(state.panelVisible==1 && state.overlayFrames==4);
    context->OMSetRenderTargets(0,nullptr,nullptr);target.Reset();buffer.Reset();staging.Reset();
    assert(SUCCEEDED(chain->ResizeBuffers(1,1024,768,DXGI_FORMAT_UNKNOWN,0)));
    state.clientHeartbeat=LONG(GetTickCount());chain->Present(0,0);assert(state.overlayFrames==5);
    ComPtr<IDXGISwapChain1> modern;
    if(SUCCEEDED(chain.As(&modern))) {
        DXGI_PRESENT_PARAMETERS parameters{};state.clientHeartbeat=LONG(GetTickCount());
        assert(SUCCEEDED(modern->Present1(0,0,&parameters)) && state.overlayFrames==6);
    }
    ExpectSound(Cue::Open);
    auto frames=state.overlayFrames;
    state.clientHeartbeat=LONG(GetTickCount()-4000);chain->Present(0,0);assert(state.panelVisible==0 && state.overlayFrames==frames);
    modern.Reset();
    // Unity can replace a swap chain for the same HWND, even if the old device
    // remains valid. Recover instead of keeping the stale chain forever.
    ds::RemoveOverlayHooks();assert(MH_Uninitialize()==MH_OK);
    chain.Reset();context.Reset();device.Reset();
    assert(reinterpret_cast<WNDPROC>(GetWindowLongPtrW(window,GWLP_WNDPROC))==DefWindowProcW);
    assert(SUCCEEDED(D3D11CreateDeviceAndSwapChain(nullptr,D3D_DRIVER_TYPE_WARP,nullptr,0,nullptr,0,D3D11_SDK_VERSION,&desc,&chain,&device,nullptr,&context)));
    assert(MH_Initialize()==MH_OK && ds::InstallOverlay(&state,RecordSound) && MH_ApplyQueued()==MH_OK);
    state.panelCommand=2;state.clientHeartbeat=LONG(GetTickCount());chain->Present(0,0);assert(state.overlayFrames==frames+1);
    ComPtr<IDXGISwapChain> replacement;
    assert(SUCCEEDED(D3D11CreateDeviceAndSwapChain(nullptr,D3D_DRIVER_TYPE_WARP,nullptr,0,nullptr,0,D3D11_SDK_VERSION,&desc,&replacement,nullptr,nullptr,nullptr)));
    state.clientHeartbeat=LONG(GetTickCount());replacement->Present(0,0);assert(state.overlayFrames==frames+2);
    // Select every native-style category in the hidden renderer. No desktop mouse/keyboard
    // or real game process participates in this UI verification.
    ComPtr<ID3D11Device> previewDevice;ComPtr<ID3D11DeviceContext> previewContext;ComPtr<ID3D11Texture2D> previewBuffer,previewStaging;ComPtr<ID3D11RenderTargetView> previewView;
    assert(SUCCEEDED(replacement->GetDevice(IID_PPV_ARGS(&previewDevice))));previewDevice->GetImmediateContext(&previewContext);
    assert(SUCCEEDED(replacement->GetBuffer(0,IID_PPV_ARGS(&previewBuffer))));
    assert(SUCCEEDED(previewDevice->CreateRenderTargetView(previewBuffer.Get(),nullptr,&previewView)));
    D3D11_TEXTURE2D_DESC previewDesc{};previewBuffer->GetDesc(&previewDesc);previewDesc.Usage=D3D11_USAGE_STAGING;previewDesc.BindFlags=0;previewDesc.CPUAccessFlags=D3D11_CPU_ACCESS_READ;previewDesc.MiscFlags=0;
    assert(SUCCEEDED(previewDevice->CreateTexture2D(&previewDesc,nullptr,&previewStaging)));
    state.challengeNormalChance=1000;state.challengeBossChance=5000;state.challengeQuantity=3;state.enabled|=ds::RuneMaximum|ds::ChallengeRate|ds::ChallengeQuantity;
    state.walletSelection=0;state.walletTargets[0]=100000;state.walletReadIndex=0;state.walletReadStatus=1;state.walletBalance=INT_MIN;
    state.enabled|=ds::NoCooldown|ds::AutoRetry;
    auto& io=ImGui::GetIO();
    auto layoutFrame=[&](ImVec2 screen) {
        io.DisplaySize=screen;io.DeltaTime=1.0f/60;
        ImGui::NewFrame();ds::DrawPanel(&state);ImGui::Render();
    };
    sounds.clear();
    // One preview per sidebar category, in sidebar order.
    const wchar_t* previews[]={L"panel-combat.bmp",L"panel-income.bmp",L"panel-capacity.bmp",L"panel-unlocks.bmp",
        L"panel-runes.bmp",L"panel-wallet.bmp",L"panel-settings.bmp"};
    const int pageCount=int(std::size(previews));
    for(int tabIndex=0;tabIndex<pageCount;++tabIndex) {
        auto* root=ImGui::FindWindowByName("DUNGEON SLASHER  |  F2##trainer");assert(root);
        root->StateStorage.SetInt(root->GetID("Page"),tabIndex);
        for(auto* child:root->DC.ChildWindows)ImGui::SetScrollY(child,0);
        // Let the opening and tab transition settle at a fixed time step.
        for(int i=0;i<24;++i)layoutFrame({float(previewDesc.Width),float(previewDesc.Height)});
        for(int frame=0;frame<2;++frame){previewContext->ClearRenderTargetView(previewView.Get(),clear);state.clientHeartbeat=LONG(GetTickCount());assert(SUCCEEDED(replacement->Present(0,0)));}
        assert(root->StateStorage.GetInt(root->GetID("Page"))==tabIndex && root->ScrollMax.y==0);
        assert(root->Pos.x>=0 && root->Pos.y>=0 && root->Pos.x+root->Size.x<=ImGui::GetIO().DisplaySize.x+1 && root->Pos.y+root->Size.y<=ImGui::GetIO().DisplaySize.y+1);
        previewContext->CopyResource(previewStaging.Get(),previewBuffer.Get());D3D11_MAPPED_SUBRESOURCE previewPixels{};
        assert(SUCCEEDED(previewContext->Map(previewStaging.Get(),0,D3D11_MAP_READ,0,&previewPixels)));
        std::vector<unsigned char> bytes(previewDesc.Width*previewDesc.Height*4);
        for(unsigned y=0;y<previewDesc.Height;++y)for(unsigned x=0;x<previewDesc.Width;++x) {
            auto* from=static_cast<unsigned char*>(previewPixels.pData)+y*previewPixels.RowPitch+x*4;
            const size_t to=((previewDesc.Height-y-1)*previewDesc.Width+x)*4;
            bytes[to]=from[2];bytes[to+1]=from[1];bytes[to+2]=from[0];bytes[to+3]=255;
        }
        previewContext->Unmap(previewStaging.Get(),0);
        auto tabFile=file.parent_path()/previews[tabIndex];
        BITMAPFILEHEADER bmp{};bmp.bfType=0x4d42;bmp.bfOffBits=sizeof(bmp)+sizeof(BITMAPINFOHEADER);bmp.bfSize=bmp.bfOffBits+DWORD(bytes.size());
        BITMAPINFOHEADER layout{};layout.biSize=sizeof(layout);layout.biWidth=LONG(previewDesc.Width);layout.biHeight=LONG(previewDesc.Height);layout.biPlanes=1;layout.biBitCount=32;
        std::ofstream capture(tabFile,std::ios::binary);capture.write(reinterpret_cast<char*>(&bmp),sizeof(bmp));capture.write(reinterpret_cast<char*>(&layout),sizeof(layout));capture.write(reinterpret_cast<char*>(bytes.data()),bytes.size());assert(capture.good());
    }
    // Exercise layout and category activation at real game aspect ratios,
    // independently of the hidden Win32 fixture's client rectangle.
    for(ImVec2 screen:{ImVec2(640,480),ImVec2(800,600),ImVec2(1024,640),ImVec2(1280,720),
                       ImVec2(1920,1080),ImVec2(3440,1440),ImVec2(3840,2160),ImVec2(2560,1600)}) {
        for(int page=0;page<pageCount;++page) {
            auto* root=ImGui::FindWindowByName("DUNGEON SLASHER  |  F2##trainer");
            root->StateStorage.SetInt(root->GetID("Page"),page);
            layoutFrame(screen);layoutFrame(screen);
            assert(root->ScrollMax.y==0 && root->ScrollMax.x==0);
            assert(root->Pos.x>=0 && root->Pos.y>=0 && root->Pos.x+root->Size.x<=screen.x+1 && root->Pos.y+root->Size.y<=screen.y+1);
            assert(root->DC.ChildWindows[0]->ScrollMax.y==0);
            for(auto* child:root->DC.ChildWindows)assert(child->ScrollMax.x==0);
        }
    }
    auto* root=ImGui::FindWindowByName("DUNGEON SLASHER  |  F2##trainer");
    auto* nav=root->DC.ChildWindows[0];
    ImVec2 clickScreen(2560,1600);
    assert(sounds.empty());
    auto clickAt=[&](ImVec2 point) {
        io.AddMousePosEvent(point.x,point.y);layoutFrame(clickScreen);
        io.AddMouseButtonEvent(0,true);layoutFrame(clickScreen);
        io.AddMouseButtonEvent(0,false);layoutFrame(clickScreen);
        return root->StateStorage.GetInt(root->GetID("Page"));
    };
    // Click down the whole sidebar: every category is reachable, in order.
    std::vector<int> reached;
    for(float y=nav->Pos.y+4;y<nav->Pos.y+nav->Size.y;y+=12) {
        const int page=clickAt(ImVec2(nav->Pos.x+60,y));
        if(reached.empty() || reached.back()!=page)reached.push_back(page);
    }
    assert((reached==std::vector<int>{0,1,2,3,4,5,6}));
    assert(clickAt(ImVec2(nav->Pos.x+60,nav->Pos.y+30))==0);
    std::cout<<"PASS: seven native-style categories, sidebar mouse activation in order, eight layouts from 640x480 to 4K incl. ultrawide\n";
    assert(sounds.size()==pageCount+1);
    for(auto sound:sounds)assert(sound.cue==Cue::Page && sound.volume==35);
    sounds.clear();
    // Compare the pixels inside the same switch before hover, during hover,
    // while held, and in the frame in which the click changes its state.
    const ImVec2 switchScreen(float(previewDesc.Width),float(previewDesc.Height));
    io.MouseDrawCursor=false;
    io.AddMousePosEvent(0,0);layoutFrame(switchScreen);layoutFrame(switchScreen);
    auto* features=root->DC.ChildWindows[1];ImGui::SetScrollY(features,0);layoutFrame(switchScreen);
    for(int i=0;i<20;++i)layoutFrame(switchScreen);
    const ImVec2 start=features->DC.CursorStartPos;
    const ImGuiID god=features->GetID("无敌");
    // A section title precedes the first switch; find the switch's top edge.
    ImVec2 mouse(start.x+18,-1);
    for(float y=start.y;y<start.y+200 && mouse.y<0;y+=1) {
        io.AddMousePosEvent(mouse.x,y);layoutFrame(switchScreen);
        if(ImGui::GetCurrentContext()->HoveredId==god)mouse.y=y+18;
    }
    assert(mouse.y>0);
    io.AddMousePosEvent(0,0);layoutFrame(switchScreen);
    ID3D11RenderTargetView* switchTarget=previewView.Get();
    previewContext->OMSetRenderTargets(1,&switchTarget,nullptr);
    auto regionPixels=[&](int x,int y,int w,int h) {
        previewContext->ClearRenderTargetView(switchTarget,clear);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        previewContext->CopyResource(previewStaging.Get(),previewBuffer.Get());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        assert(SUCCEEDED(previewContext->Map(previewStaging.Get(),0,D3D11_MAP_READ,0,&mapped)));
        std::vector<unsigned char> pixels;
        pixels.reserve(w*h*4);
        for(int i=0;i<h;++i) {
            const auto* row=static_cast<const unsigned char*>(mapped.pData)+(y+i)*mapped.RowPitch+x*4;
            pixels.insert(pixels.end(),row,row+w*4);
        }
        previewContext->Unmap(previewStaging.Get(),0);
        return pixels;
    };
    auto switchPixels=[&] {return regionPixels(int(mouse.x)-7,int(mouse.y)-7,14,14);};
    auto pixelsOfFrame=[&] {return regionPixels(0,0,int(previewDesc.Width),int(previewDesc.Height));};
    assert(state.enabled&ds::God);
    const auto enabledPixels=switchPixels();
    io.AddMousePosEvent(mouse.x,mouse.y);layoutFrame(switchScreen);
    assert(ImGui::GetCurrentContext()->HoveredId==god && switchPixels()==enabledPixels);
    io.AddMouseButtonEvent(0,true);layoutFrame(switchScreen);
    assert(ImGui::GetActiveID()==god && switchPixels()==enabledPixels && sounds.empty());
    io.AddMouseButtonEvent(0,false);layoutFrame(switchScreen);
    const auto disabledPixels=switchPixels();
    assert(!(state.enabled&ds::God) && disabledPixels!=enabledPixels);
    ExpectSound(Cue::Disable);
    io.AddMousePosEvent(0,0);layoutFrame(switchScreen);
    assert(switchPixels()==disabledPixels);
    std::cout<<"PASS: switch stays visible on hover/press and updates on click\n";
    // Exercise the real controls through ImGui IO. Never send desktop
    // input or open a physical playback device in this test.
    clickScreen=switchScreen;
    auto locate=[&](ImGuiWindow* window,const char* label,float xFraction) {
        const ImGuiID id=window->GetID(label);
        ImVec2 at(window->Pos.x+window->Size.x*xFraction,window->Pos.y+5);
        for(;at.y<window->Pos.y+window->Size.y;at.y+=8) {
            io.AddMousePosEvent(at.x,at.y);layoutFrame(switchScreen);
            if(ImGui::GetCurrentContext()->HoveredId==id)return at;
        }
        std::cerr<<"Panel control not reachable: "<<label<<std::endl;
        assert(false);return at;
    };
    clickAt(mouse);ExpectSound(Cue::Enable);
    const auto enabledBefore=state.enabled;
    assert(clickAt(locate(nav,"连接与设置",.3f))==6);
    ExpectSound(Cue::Page);
    layoutFrame(switchScreen);
    auto* settings=root->DC.ChildWindows[1];
    const auto motionButton=locate(settings,"界面动效",.06f);
    const auto soundButton=locate(settings,"操作音效",.56f);
    const auto slider=locate(settings,"##volume",.58f);
    const auto listen=locate(settings,"试听",.91f);
    const auto mute=locate(root,"##panel-sound",.78f);
    assert(sounds.empty());
    clickAt(slider);
    int volume=state.panelVolume;
    assert(volume>40 && volume<100);
    ExpectSound(Cue::Tick,volume);
    clickAt(listen);ExpectSound(Cue::Apply,volume);
    clickAt(mute);ExpectSound(Cue::Silence,0);
    assert(!state.panelSound && state.panelMotion && state.enabled==enabledBefore);
    clickAt({slider.x-75,slider.y});clickAt(listen);
    assert(state.panelVolume==volume && sounds.empty());
    clickAt(motionButton);
    assert(!state.panelMotion && !state.panelSound);
    io.AddMousePosEvent(0,0);layoutFrame(switchScreen);
    auto stationary=pixelsOfFrame();
    for(int i=0;i<30;++i)layoutFrame(switchScreen);
    assert(pixelsOfFrame()==stationary);
    assert(clickAt(locate(nav,"战斗与移动",.3f))==0);
    clickAt(mouse);clickAt(mouse);
    assert(clickAt(locate(nav,"连接与设置",.3f))==6);
    assert(sounds.empty() && state.enabled==enabledBefore);
    clickAt(soundButton);ExpectSound(Cue::Enable,volume);
    assert(!state.panelMotion && state.panelSound);
    clickAt(motionButton);ExpectSound(Cue::Enable,volume);
    assert(state.panelMotion && state.panelSound && state.enabled==enabledBefore);
    io.AddMousePosEvent(0,0);layoutFrame(switchScreen);
    auto animated=pixelsOfFrame();
    for(int i=0;i<30;++i)layoutFrame(switchScreen);
    assert(pixelsOfFrame()!=animated && sounds.empty());
    clickAt(soundButton);ExpectSound(Cue::Silence,0);
    state.clientHeartbeat=LONG(GetTickCount());state.panelCommand=3;
    assert(SUCCEEDED(replacement->Present(0,0)) && !state.panelVisible);
    state.clientHeartbeat=LONG(GetTickCount());state.panelCommand=2;
    assert(SUCCEEDED(replacement->Present(0,0)) && state.panelVisible);
    assert(sounds.empty() && !state.panelSound && state.panelVolume==volume);
    clickAt(mute);ExpectSound(Cue::Enable,volume);
    // Exercise both result sounds with synthetic status transitions only.
    // This fixture has no game runtime, save data or command consumer.
    assert(clickAt(locate(nav,"角色与解锁",.3f))==3);ExpectSound(Cue::Page,volume);
    layoutFrame(switchScreen);
    const auto action=locate(root->DC.ChildWindows[1],"一键永久解锁技能和圣物",.25f);
    state.clientHeartbeat=LONG(GetTickCount());
    clickAt(action);ExpectSound(Cue::Tick,volume);
    assert(state.unlockStatus==1);
    state.unlockCommand=0;state.unlockStatus=2;layoutFrame(switchScreen);
    assert(sounds.empty());
    state.unlockStatus=-1;layoutFrame(switchScreen);ExpectSound(Cue::Alert,volume);
    for(int i=0;i<10;++i)layoutFrame(switchScreen);
    assert(sounds.empty());
    clickAt(action);ExpectSound(Cue::Tick,volume);
    state.unlockCommand=0;state.unlockStatus=3;layoutFrame(switchScreen);
    ExpectSound(Cue::Apply,volume);
    layoutFrame(switchScreen);assert(sounds.empty());
    clickAt(locate(root,"全部关闭  F8",.39f));ExpectSound(Cue::Disable,volume);
    assert(state.enabled==0 && state.panelSound && state.panelMotion && state.panelVolume==volume);
    std::cout<<"PASS: mouse-only feedback controls, mute across close/reopen, slider, audition, F8, animated vs static pixels\n";
    previewContext->OMSetRenderTargets(0,nullptr,nullptr);
    previewView.Reset();previewStaging.Reset();previewBuffer.Reset();previewContext.Reset();previewDevice.Reset();
    ds::RemoveOverlayHooks();assert(MH_Uninitialize()==MH_OK);
    replacement.Reset();
    assert(reinterpret_cast<WNDPROC>(GetWindowLongPtrW(window,GWLP_WNDPROC))==DefWindowProcW);
    chain.Reset();context.Reset();device.Reset();DestroyWindow(window);UnregisterClassW(name,cls.hInstance);
    std::cout<<"PASS: hidden D3D11 WARP Present/Resize hooks, Chinese panel pixels, render target restore, commands, heartbeat expiry; preview="<<file.string()<<"\n";
}
