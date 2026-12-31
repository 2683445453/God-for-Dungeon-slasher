#pragma once
// Small two-tone pixel glyphs drawn at the panel's current DPI. No font
// fallback or extra texture is needed for the sidebar and sound controls.
namespace nativeui {
enum class Icon { Sword, Coins, Chest, Key, Rune, Purse, Gear, Sound, Mute, Fire };
inline constexpr const char* Icons[][13]={
    { // Sword
    "         ####","        ##++#","       ##+++#","      ##+++#","     ##+++#",
    " #  ##+++#"," ###+++##","  ##++##","   ####","  ## ###"," ##    #","###","##"},
    { // Coin stacks
    "","  ######"," ##++++##"," ########"," #+####+#"," ########",
    " #+## #####"," ### ##+++##"," #+#########"," #####+###+#","    ########","     ######",""},
    { // Chest
    "","  #########"," ##+#####+##"," #++#+++#++#"," #++#+++#++#",
    " ###########"," ##+#####+##"," ##+#+++#+##"," ##+##+##+##"," ##+#####+##"," ###########","",""},
    { // Key
    "       ####","      ##++##","     ##+  +##","     #+    +#","     ##+  +##",
    "    ####++##","   ##++####","  ##++#"," ##++##","##++#+#","##+##","####","  ##"},
    { // Rune
    "     ###","    ##+##","   ##+++##","  ##++#++##"," ##++###++##",
    "##++## ##++##","#++## + ##++#","##++## ##++##"," ##++###++##","  ##++#++##","   ##+++##","    ##+##","     ###"},
    { // Purse
    "   ##   ##","   ### ###","    #+++#","   #######","   ##+++##",
    "  ##+++++##"," ##++###++##"," #++#+++#++#"," #++#+++#++#"," #+++###+++#"," ##+++++++##","  #########",""},
    { // Gear
    "     ###","  #  #+#  #"," #+#######+#","  ##+++++##","  #++###++#",
    "###++# #++###","#+#++   ++#+#","###++# #++###","  #++###++#","  ##+++++##"," #+#######+#","  #  #+#  #","     ###"},
    { // Speaker
    "","      #","     ##   #","    #+#    #"," ####+# #  #",
    " #++++#  #  #"," #++++#  #  #"," #++++#  #  #"," ####+# #  #","    #+#    #","     ##   #","      #",""},
    { // Muted
    "","      #","     ##","    #+#"," ####+# #   #",
    " #++++#  # #"," #++++#   #"," #++++#  # #"," ####+# #   #","    #+#","     ##","      #",""},
    { // Fire
    "      #","      ##","     #+#","   # #++#","  ## #++#  #",
    "  #+##++## #"," ##++++++###"," #+++**+++#"," #++****++#","  #++**++#","   ######"," ###+##+###"," #  ####  #"}
};

inline void Glyph(Icon icon,ImVec2 center,float size,ImU32 dark,ImU32 light) {
    const float cell=size/13;
    const auto& rows=Icons[int(icon)];
    auto* draw=ImGui::GetWindowDrawList();
    const ImU32 colors[]={ImGui::GetColorU32(dark),ImGui::GetColorU32(light),ImGui::GetColorU32(IM_COL32(255,245,174,255))};
    for(int y=0;y<13;++y) {
        for(int x=0;rows[y][x];) {
            const char c=rows[y][x];int end=x+1;
            while(rows[y][end]==c)++end;
            if(c!=' ')draw->AddRectFilled(
                ImVec2(std::round(center.x+(x-6.5f)*cell),std::round(center.y+(y-6.5f)*cell)),
                ImVec2(std::round(center.x+(end-6.5f)*cell),std::round(center.y+(y-5.5f)*cell)),
                colors[c=='#'?0:c=='+'?1:2]);
            x=end;
        }
    }
}

inline void Diamond(ImVec2 at,float r,ImU32 color) {
    ImGui::GetWindowDrawList()->AddQuadFilled({at.x,at.y-r},{at.x+r,at.y},{at.x,at.y+r},{at.x-r,at.y},ImGui::GetColorU32(color));
}

inline float Ease(float age,float duration) {
    float t=std::clamp(age/duration,0.f,1.f);
    return 1-(1-t)*(1-t)*(1-t);
}
struct Motion {
    bool enabled=false;
    float dt=0,age=0,pageAge=0,marker=0,cueAge=1;
    int current=-1;
    void StartFrame(bool animate) {
        enabled=animate;
        dt=std::clamp(ImGui::GetIO().DeltaTime,0.f,.05f);
        age=animate?age+dt:1;
        pageAge=animate?pageAge+dt:1;
        cueAge=animate?cueAge+dt:1;
    }
    void Select(int page) {
        if(current<0 || !enabled)marker=float(page);
        if(current!=page) {
            current=page;
            pageAge=enabled?dt:1;
        }
        marker+=(page-marker)*(1-std::exp(-dt*23));
        if(std::abs(marker-page)<.002f)marker=float(page);
    }
    // Per-item storage keeps state scoped to the ImGui context and ID stack.
    // Use only auxiliary IDs, leaving the actual checkbox value authoritative.
    float Approach(ImGuiID key,float target,float speed) const {
        auto* store=ImGui::GetStateStorage();
        const float from=store->GetFloat(key,0);
        float next=enabled?from+(target-from)*(1-std::exp(-dt*speed)):target;
        if(std::abs(target-next)<.002f)next=target;
        if(next!=from)store->SetFloat(key,next);
        return next;
    }
    float Hover() const {
        return Approach(ImGui::GetItemID()^0x94bfca60u,ImGui::IsItemHovered()?1.f:0.f,24);
    }
    float Press() const {
        return Approach(ImGui::GetItemID()^0x65881249u,ImGui::IsItemActive()?1.f:0.f,45);
    }
    float Flash(bool activated) const {
        auto* store=ImGui::GetStateStorage();
        auto key=ImGui::GetItemID()^0x56a432b3u;
        if(activated && enabled)store->SetFloat(key,float(ImGui::GetTime()));
        return enabled?1-Ease(float(ImGui::GetTime())-store->GetFloat(key,-1),.23f):0;
    }
};
inline Motion motion;

inline void Hearth(ImVec2 middle) {
    auto* draw=ImGui::GetWindowDrawList();
    const float t=motion.enabled?motion.age:0;
    const float pulse=.5f+.5f*std::sin(4.5f*t);
    for(int i=3;i>0;--i)
        draw->AddCircleFilled(middle,S(14+i*6+pulse*2),ImGui::GetColorU32(IM_COL32(255,150,32,14)));
    Glyph(Icon::Fire,middle,S(43),IM_COL32(242,112,43,255),IM_COL32(255,185,55,255));
    if(motion.enabled)for(int i=0;i<4;++i) {
        const float f=std::fmod(t*.83f+i*.257f,1.f);
        const float x=middle.x+S((i%2==0?1.f:-1.f)*(9+5*std::sin(t*3+i)));
        const float y=middle.y-S(7+f*24);
        const int opacity=int(213*std::sin(f*3.14159f));
        draw->AddRectFilled({x,y},{x+S(3),y+S(3)},ImGui::GetColorU32(IM_COL32(255,213,99,opacity)));
    }
}
}
