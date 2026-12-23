#pragma once
#include <windows.h>
int  TtsInit(void);
void TtsSpeak(const wchar_t* text);
void TtsStop(void);
void TtsShutdown(void);
