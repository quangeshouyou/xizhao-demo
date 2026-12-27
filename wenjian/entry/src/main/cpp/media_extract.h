#ifndef MEDIA_EXTRACT_H
#define MEDIA_EXTRACT_H
#include <napi/native_api.h>
napi_value ProbeTracks(napi_env env, napi_callback_info info);
napi_value ExtractWav(napi_env env, napi_callback_info info);
#endif
