#include <napi/native_api.h>
#include <multimedia/player_framework/native_avsource.h>
#include <multimedia/player_framework/native_avdemuxer.h>
#include <multimedia/player_framework/native_avformat.h>
#include <multimedia/player_framework/native_avcodec_audiocodec.h>
#include <multimedia/player_framework/native_avbuffer.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <deque>
#include <map>
#include <mutex>
#include <condition_variable>

struct State {
    std::mutex m;
    std::condition_variable cv;
    std::deque<uint32_t> inQ;
    std::deque<uint32_t> outQ;
    std::map<uint32_t, OH_AVBuffer*> inBuf;
    std::map<uint32_t, OH_AVBuffer*> outBuf;
    FILE* wav = nullptr;
    uint32_t dataBytes = 0;
    bool eos = false;
};

static void OnErr(OH_AVCodec*, int32_t, void* u) { auto* s=(State*)u; std::lock_guard<std::mutex> l(s->m); s->eos=true; s->cv.notify_all(); }
static void OnFmt(OH_AVCodec*, OH_AVFormat*, void*) {}
static void OnIn(OH_AVCodec*, uint32_t i, OH_AVBuffer* b, void* u) {
    auto* s=(State*)u; std::lock_guard<std::mutex> l(s->m); s->inBuf[i]=b; s->inQ.push_back(i); s->cv.notify_all();
}
static void OnOut(OH_AVCodec*, uint32_t i, OH_AVBuffer* b, void* u) {
    auto* s=(State*)u; std::lock_guard<std::mutex> l(s->m); s->outBuf[i]=b; s->outQ.push_back(i); s->cv.notify_all();
}

static void Put32(FILE* f, uint32_t v) { fwrite(&v,4,1,f); }
static void Put16(FILE* f, uint16_t v) { fwrite(&v,2,1,f); }

static int DoExtract(const std::string& path, const std::string& out) {
    int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0) return -1;
    struct stat st; fstat(fd,&st);
    OH_AVSource* src = OH_AVSource_CreateWithFD(fd,0,st.st_size);
    if (!src) { close(fd); return -2; }
    OH_AVFormat* sf = OH_AVSource_GetSourceFormat(src);
    int32_t count=0; OH_AVFormat_GetIntValue(sf,"track_count",&count); OH_AVFormat_Destroy(sf);
    int track=-1; std::string mime; int32_t sr=16000, ch=1;
    for (int i=0;i<count;i++) {
        OH_AVFormat* tf=OH_AVSource_GetTrackFormat(src,i);
        if (!tf) continue;
        const char* type=nullptr;
        OH_AVFormat_GetStringValue(tf,"track_type",&type);
        if (type && strcmp(type,"audio")==0) {
            const char* m=nullptr; OH_AVFormat_GetStringValue(tf,"codec_mime",&m); if (m) mime=m;
            OH_AVFormat_GetIntValue(tf,"audio_sample_rate",&sr);
            OH_AVFormat_GetIntValue(tf,"audio_channel_count",&ch);
            track=i; OH_AVFormat_Destroy(tf); break;
        }
        OH_AVFormat_Destroy(tf);
    }
    if (track<0 || mime.empty()) { OH_AVSource_Destroy(src); close(fd); return -3; }
    OH_AVDemuxer* dx=OH_AVDemuxer_CreateWithSource(src);
    if (!dx) { OH_AVSource_Destroy(src); close(fd); return -4; }
    OH_AVDemuxer_SelectTrackByID(dx,track);
    OH_AVCodec* dec=OH_AudioCodec_CreateByMime(mime.c_str(),false);
    if (!dec) { OH_AVDemuxer_Destroy(dx); OH_AVSource_Destroy(src); close(fd); return -5; }
    State state; state.wav=fopen(out.c_str(),"wb");
    if (!state.wav) { OH_AudioCodec_Destroy(dec); OH_AVDemuxer_Destroy(dx); OH_AVSource_Destroy(src); close(fd); return -6; }
    fwrite("RIFF\0\0\0\0WAVEfmt ",1,16,state.wav); Put32(state.wav,16); Put16(state.wav,1); Put16(state.wav,(uint16_t)ch);
    Put32(state.wav,(uint32_t)sr); Put32(state.wav,(uint32_t)(sr*ch*2)); Put16(state.wav,(uint16_t)(ch*2)); Put16(state.wav,16);
    fwrite("data\0\0\0\0",1,8,state.wav);
    OH_AVFormat* cf=OH_AVFormat_Create();
    OH_AVFormat_SetIntValue(cf,"audio_sample_rate",sr);
    OH_AVFormat_SetIntValue(cf,"audio_channel_count",ch);
    OH_AVCodecCallback cb{OnErr,OnFmt,OnIn,OnOut};
    OH_AudioCodec_RegisterCallback(dec,cb,&state);
    if (OH_AudioCodec_Configure(dec,cf)!=AV_ERR_OK || OH_AudioCodec_Start(dec)!=AV_ERR_OK) {
        fclose(state.wav); OH_AVFormat_Destroy(cf); OH_AudioCodec_Destroy(dec); OH_AVDemuxer_Destroy(dx); OH_AVSource_Destroy(src); close(fd); return -7;
    }
    OH_AVFormat_Destroy(cf);
    while (!state.eos) {
        std::unique_lock<std::mutex> lk(state.m);
        state.cv.wait_for(lk,std::chrono::milliseconds(2000),[&]{return !state.inQ.empty()||state.eos;});
        if (state.eos) break;
        while (!state.inQ.empty()) {
            uint32_t idx=state.inQ.front(); state.inQ.pop_front(); OH_AVBuffer* b=state.inBuf[idx]; lk.unlock();
            OH_AVErrCode r=OH_AVDemuxer_ReadSampleBuffer(dx,(uint32_t)track,b);
            if (r!=AV_ERR_OK) { state.eos=true; break; }
            OH_AVCodecBufferAttr at; OH_AVBuffer_GetBufferAttr(b,&at);
            if (at.size<=0 || (at.flags & AVCODEC_BUFFER_FLAGS_EOS)) {
                OH_AudioCodec_PushInputBuffer(dec,idx); state.eos=true; break;
            }
            OH_AudioCodec_PushInputBuffer(dec,idx);
            lk.lock();
        }
        while (!state.outQ.empty()) {
            uint32_t oi=state.outQ.front(); state.outQ.pop_front(); OH_AVBuffer* ob=state.outBuf[oi];
            OH_AVCodecBufferAttr oa; OH_AVBuffer_GetBufferAttr(ob,&oa);
            if (oa.size>0) { fwrite(OH_AVBuffer_GetAddr(ob),1,oa.size,state.wav); state.dataBytes+=oa.size; }
            OH_AudioCodec_FreeOutputBuffer(dec,oi);
        }
    }
    fseek(state.wav,4,SEEK_SET); Put32(state.wav,36+state.dataBytes);
    fseek(state.wav,40,SEEK_SET); Put32(state.wav,state.dataBytes);
    fclose(state.wav);
    OH_AudioCodec_Stop(dec); OH_AudioCodec_Destroy(dec); OH_AVDemuxer_Destroy(dx); OH_AVSource_Destroy(src); close(fd);
    return (int)state.dataBytes;
}

napi_value ProbeTracks(napi_env env, napi_callback_info info) {
    size_t argc=1; napi_value a[1]={nullptr}; napi_get_cb_info(env,info,&argc,a,nullptr,nullptr);
    size_t len=0; napi_get_value_string_utf8(env,a[0],nullptr,0,&len); std::string p(len,'\0');
    napi_get_value_string_utf8(env,a[0],&p[0],len+1,&len);
    int fd=open(p.c_str(),O_RDONLY); if(fd<0){napi_value r;napi_create_int32(env,-1,&r);return r;}
    struct stat st; fstat(fd,&st); OH_AVSource* s=OH_AVSource_CreateWithFD(fd,0,st.st_size); int n=-2;
    if(s){OH_AVFormat* f=OH_AVSource_GetSourceFormat(s); int32_t c=0; if(f){OH_AVFormat_GetIntValue(f,"track_count",&c);OH_AVFormat_Destroy(f);} n=c; OH_AVSource_Destroy(s);} close(fd);
    napi_value r; napi_create_int32(env,n,&r); return r;
}

napi_value ExtractWav(napi_env env, napi_callback_info info) {
    size_t argc=2; napi_value a[2]={nullptr}; napi_get_cb_info(env,info,&argc,a,nullptr,nullptr);
    auto str=[](napi_env e,napi_value v){size_t l=0;napi_get_value_string_utf8(e,v,nullptr,0,&l);std::string s(l,'\0');napi_get_value_string_utf8(e,v,&s[0],l+1,&l);return s;};
    int r=DoExtract(str(env,a[0]),str(env,a[1]));
    napi_value out; napi_create_int32(env,r,&out); return out;
}
