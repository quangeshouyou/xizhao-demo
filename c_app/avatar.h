#pragma once
#include <windows.h>

int  AvatarInit(void);
void AvatarDraw(HDC dc, int mood, int tick, int dx, RECT box);
void AvatarShutdown(void);
