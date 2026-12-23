#pragma once
#include "ohos_compat.h"

typedef struct _DATA_BLOB { DWORD cbData; BYTE* pbData; } DATA_BLOB;
#define CRYPTPROTECT_UI_FORBIDDEN 0x1
#define CRYPT_STRING_BASE64 0x00000001
#define CRYPT_STRING_NOCRLF 0x40000000

#ifdef __cplusplus
extern "C" {
#endif
BOOL CryptProtectData(DATA_BLOB* pDataIn, LPCWSTR szDataDescr, DATA_BLOB* pOptionalEntropy,
                      LPVOID pvReserved, LPVOID pPromptStruct, DWORD dwFlags, DATA_BLOB* pDataOut);
BOOL CryptUnprotectData(DATA_BLOB* pDataIn, LPWSTR* ppszDataDescr, DATA_BLOB* pOptionalEntropy,
                        LPVOID pvReserved, LPVOID pPromptStruct, DWORD dwFlags, DATA_BLOB* pDataOut);
BOOL CryptStringToBinaryA(const char* pszString, DWORD cchString, DWORD dwFlags, BYTE* pbBinary,
                          DWORD* pcbBinary, DWORD* pdwSkip, DWORD* pdwFlags);
BOOL CryptBinaryToStringA(const BYTE* pbBinary, DWORD cbBinary, DWORD dwFlags, char* pszString,
                          DWORD* pcchString);
#ifdef __cplusplus
}
#endif
