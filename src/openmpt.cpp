#include "openmpt.h"

#include <type_traits>

#ifndef _WIN32
#include <dlfcn.h>
#endif

namespace openmpt {

const Api& api() {
    static Api a = [] {
        Api a{};
#ifndef _WIN32
        void* so = dlopen("libopenmpt.so.0", RTLD_NOW | RTLD_LOCAL);
        if (!so) so = dlopen("libopenmpt.so", RTLD_NOW | RTLD_LOCAL);
        if (!so) so = dlopen("libopenmpt.0.dylib", RTLD_NOW | RTLD_LOCAL);
        if (!so) return a;
        auto sym = [so](auto& fn, const char* name) {
            fn = (std::remove_reference_t<decltype(fn)>)dlsym(so, name);
        };
        sym(a.create, "openmpt_module_create_from_memory2");
        sym(a.destroy, "openmpt_module_destroy");
        sym(a.setRepeat, "openmpt_module_set_repeat_count");
        sym(a.readF32, "openmpt_module_read_interleaved_float_stereo");
        sym(a.durationSeconds, "openmpt_module_get_duration_seconds");
        a.ok = a.create && a.destroy && a.setRepeat && a.readF32;

        sym(a.numChannels, "openmpt_module_get_num_channels");
        sym(a.numOrders, "openmpt_module_get_num_orders");
        sym(a.orderPattern, "openmpt_module_get_order_pattern");
        sym(a.patternRows, "openmpt_module_get_pattern_num_rows");
        sym(a.numPatterns, "openmpt_module_get_num_patterns");
        sym(a.numInstruments, "openmpt_module_get_num_instruments");
        sym(a.numSamples, "openmpt_module_get_num_samples");
        sym(a.numSubsongs, "openmpt_module_get_num_subsongs");
        sym(a.instrumentName, "openmpt_module_get_instrument_name");
        sym(a.sampleName, "openmpt_module_get_sample_name");
        sym(a.metadata, "openmpt_module_get_metadata");
        sym(a.formatCell, "openmpt_module_format_pattern_row_channel");
        sym(a.freeString, "openmpt_free_string");
        sym(a.curOrder, "openmpt_module_get_current_order");
        sym(a.curRow, "openmpt_module_get_current_row");
        sym(a.curSpeed, "openmpt_module_get_current_speed");
        sym(a.curTempo, "openmpt_module_get_current_tempo");
        a.okInfo = a.numChannels && a.numOrders && a.orderPattern &&
                   a.patternRows && a.numPatterns && a.numInstruments &&
                   a.numSamples && a.instrumentName && a.sampleName &&
                   a.metadata && a.formatCell && a.freeString &&
                   a.curOrder && a.curRow && a.curSpeed && a.curTempo;
#endif
        return a;
    }();
    return a;
}

std::string take(const char* s) {
    std::string out = s ? s : "";
    if (s && api().freeString) api().freeString(s);
    return out;
}

}  // namespace openmpt
