#include <napi/native_api.h>
#include "media_extract.h"

EXTERN_C_START
static napi_value Init(napi_env env, napi_value exports) {
    napi_property_descriptor desc[] = {
        {"probeTracks", nullptr, ProbeTracks, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"extractWav", nullptr, ExtractWav, nullptr, nullptr, nullptr, napi_default, nullptr}
    };
    napi_define_properties(env, exports, 2, desc);
    return exports;
}
EXTERN_C_END

static napi_module mediaModule = {
    1, 0, nullptr, Init, "mediaextract", nullptr, {0}
};
extern "C" __attribute__((constructor)) void RegisterMediaModule(void) {
    napi_module_register(&mediaModule);
}
