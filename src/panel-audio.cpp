#include "protocol.h"
#include "panel-audio.h"
#include <mmsystem.h>
#include <array>
#include <atomic>
#include <cstring>
#pragma comment(lib,"winmm.lib")

namespace ds::panel {
int Samples(Cue cue, int volume, std::span<int16_t> output) {
    if(cue<=Cue::Silence || cue>Cue::Alert || volume<=0)return 0;
    HMODULE module=nullptr;
    if(!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&Samples),&module))return 0;
    auto resource=FindResourceW(module,MAKEINTRESOURCEW(300+int(cue)),RT_RCDATA);
    if(!resource)return 0;
    const DWORD length=SizeofResource(module,resource);
    const auto* bytes=static_cast<const unsigned char*>(LockResource(LoadResource(module,resource)));
    if(!bytes || length<=44 || (length-44)%2 || length-44>output.size_bytes() ||
       memcmp(bytes,"RIFF",4) || memcmp(bytes+8,"WAVEfmt ",8) || memcmp(bytes+36,"data",4))return 0;
    WAVEFORMATEX format{};std::memcpy(&format,bytes+20,16);
    DWORD payload=0;std::memcpy(&payload,bytes+40,4);
    if(format.wFormatTag!=WAVE_FORMAT_PCM || format.nChannels!=1 || format.nSamplesPerSec!=SampleRate ||
       format.wBitsPerSample!=16 || format.nBlockAlign!=2 || format.nAvgBytesPerSec!=SampleRate*2 ||
       payload!=length-44 || payload>MaxSamples*2)return 0;
    const int size=int(payload/2);
    std::memcpy(output.data(),bytes+44,payload);
    // Local gain only. Never change the game's audio session or system volume.
    volume=std::min(volume,100);
    for(int i=0;i<size;++i)output[i]=int16_t(int(output[i])*volume/100);
    return size;
}

namespace {
// Only the resident worker touches WinMM or owns playback buffers. Keep just
// the latest input so holding +/- cannot build a backlog of stale sounds.
std::atomic<unsigned> pending{};
HANDLE Signal() {
    static HANDLE ready=CreateEventW(nullptr,FALSE,FALSE,nullptr);
    return ready;
}
struct Player {
    HWAVEOUT device=nullptr;
    WAVEHDR header{};
    std::array<int16_t,MaxSamples> pcm{};
    ULONGLONG lastUse=0,retryAfter=0;

    bool Stop() {
        if(!device || !header.lpData)return true;
        if(!(header.dwFlags&WHDR_DONE))waveOutReset(device);
        if(waveOutUnprepareHeader(device,&header,sizeof(header))!=MMSYSERR_NOERROR)return false;
        header={};
        return true;
    }
    void Close() {
        if(device && Stop() && waveOutClose(device)==MMSYSERR_NOERROR)device=nullptr;
    }
    void Play(Cue cue,int volume) {
        if(!Stop())return;
        const auto now=GetTickCount64();
        if(cue==Cue::Silence || volume<=0){Close();return;}
        if(now<retryAfter)return;
        const int samples=Samples(cue,volume,pcm);
        if(!samples)return;
        if(!device) {
            WAVEFORMATEX format{WAVE_FORMAT_PCM,1,SampleRate,2*SampleRate,2,16,0};
            if(waveOutOpen(&device,WAVE_MAPPER,&format,0,0,CALLBACK_NULL)!=MMSYSERR_NOERROR) {
                device=nullptr;retryAfter=now+5000;return;
            }
        }
        lastUse=now;
        header.lpData=reinterpret_cast<LPSTR>(pcm.data());
        header.dwBufferLength=DWORD(samples*sizeof(int16_t));
        if(waveOutPrepareHeader(device,&header,sizeof(header))!=MMSYSERR_NOERROR) {
            header={};Close();retryAfter=now+5000;return;
        }
        if(waveOutWrite(device,&header,sizeof(header))!=MMSYSERR_NOERROR) {
            Close();retryAfter=now+5000;
        }
    }
};
}

void Post(Cue cue,int volume) {
    const auto request=(unsigned(cue)<<8)|unsigned(std::clamp(volume,0,100));
    pending.store(request+1);
    if(auto signal=Signal())SetEvent(signal);
}
void WaitForSound(unsigned timeoutMs) {
    static Player player;
    auto signal=Signal();
    if(!signal){Sleep(timeoutMs);return;}
    if(WaitForSingleObject(signal,timeoutMs)==WAIT_OBJECT_0) {
        if(auto request=pending.exchange(0)) {
            --request;
            player.Play(Cue(request>>8),int(request&255));
        }
    }
    if(player.device && GetTickCount64()-player.lastUse>3000)player.Close();
}
}
