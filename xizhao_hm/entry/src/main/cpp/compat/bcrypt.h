#pragma once
#include "ohos_compat.h"

typedef void* BCRYPT_ALG_HANDLE;
typedef void* BCRYPT_HASH_HANDLE;

#define BCRYPT_SHA256_ALGORITHM L"SHA256"
#define BCRYPT_SHA1_ALGORITHM L"SHA1"
#define BCRYPT_SHA512_ALGORITHM L"SHA512"
#define BCRYPT_MD5_ALGORITHM L"MD5"
#define BCRYPT_RNG_ALGORITHM L"RNG"
#define BCRYPT_USE_SYSTEM_PREFERRED_RNG 0x00000002
#define BCRYPT_ALG_HANDLE_HMAC_FLAG 0x00000008

#ifdef __cplusplus
extern "C" {
#endif
NTSTATUS BCryptOpenAlgorithmProvider(BCRYPT_ALG_HANDLE* phAlg, LPCWSTR alg, LPCWSTR impl, ULONG flags);
NTSTATUS BCryptCloseAlgorithmProvider(BCRYPT_ALG_HANDLE hAlg, ULONG flags);
NTSTATUS BCryptCreateHash(BCRYPT_ALG_HANDLE hAlg, BCRYPT_HASH_HANDLE* phHash, BYTE* obj, ULONG cbObj,
                          BYTE* secret, ULONG cbSecret, ULONG flags);
NTSTATUS BCryptHashData(BCRYPT_HASH_HANDLE hHash, BYTE* data, ULONG len, ULONG flags);
NTSTATUS BCryptFinishHash(BCRYPT_HASH_HANDLE hHash, BYTE* out, ULONG outLen, ULONG flags);
NTSTATUS BCryptDestroyHash(BCRYPT_HASH_HANDLE hHash);
NTSTATUS BCryptGenRandom(BCRYPT_ALG_HANDLE hAlg, BYTE* buf, ULONG len, ULONG flags);
NTSTATUS BCryptDeriveKeyPBKDF2(BCRYPT_ALG_HANDLE hAlg, BYTE* pwd, ULONG pwdLen, BYTE* salt, ULONG saltLen,
                               ULONGLONG iter, BYTE* out, ULONG outLen, ULONG flags);
#ifdef __cplusplus
}
#endif
