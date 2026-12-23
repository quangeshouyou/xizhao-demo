#include "tts.h"
#include <sapi.h>

static ISpVoice* g_voice = NULL;
static int g_coinit = 0;

int TtsInit(void) {
    HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    g_coinit = SUCCEEDED(hr);
    hr = CoCreateInstance(&CLSID_SpVoice, NULL, CLSCTX_ALL, &IID_ISpVoice, (void**)&g_voice);
    if (FAILED(hr) || !g_voice) { g_voice = NULL; return 0; }
    return 1;
}
void TtsSpeak(const wchar_t* text) {
    if (g_voice && text && text[0]) g_voice->lpVtbl->Speak(g_voice, text, SPF_ASYNC | SPF_PURGEBEFORESPEAK, NULL);
}
void TtsStop(void) { if (g_voice) g_voice->lpVtbl->Speak(g_voice, L"", SPF_ASYNC | SPF_PURGEBEFORESPEAK, NULL); }
void TtsShutdown(void) {
    if (g_voice) { g_voice->lpVtbl->Release(g_voice); g_voice = NULL; }
    if (g_coinit) { CoUninitialize(); g_coinit = 0; }
}
