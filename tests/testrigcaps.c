#include <stdio.h>
#include "hamlib/rig.h"

static int check_selectors(rig_model_t model)
{
    const struct rig_caps *caps = rig_get_caps(model);

    if (!caps)
    {
        return 1;
    }

    const uint64_t expected[] =
    {
        [RIG_CAPS_TARGETABLE_VFO] = caps->targetable_vfo,
        [RIG_CAPS_RIG_MODEL] = caps->rig_model,
        [RIG_CAPS_PORT_TYPE] = caps->port_type,
        [RIG_CAPS_PTT_TYPE] = caps->ptt_type,
        [RIG_CAPS_HAS_GET_LEVEL] = caps->has_get_level,
        [RIG_CAPS_HAS_SET_LEVEL] = caps->has_set_level
    };

    for (size_t i = 0; i < sizeof(expected) / sizeof(expected[0]); ++i)
    {
        if (rig_get_caps_int(model, i) != expected[i])
        {
            fprintf(stderr, "Model %d has wrong capability %zu\n", model, i);
            return 1;
        }
    }

    if (rig_get_function_ptr(model, RIG_FUNCTION_SEND_VOICE_MEM)
            != (void *)caps->send_voice_mem
            || rig_get_function_ptr(model, RIG_FUNCTION_STOP_VOICE_MEM)
            != (void *)caps->stop_voice_mem)
    {
        fprintf(stderr, "Model %d has wrong voice memory hooks\n", model);
        return 1;
    }

    return 0;
}

int main(void)
{
    printf("Check rig_caps offsets\n");
    printf("If structure changes will break shared library API\n");
    RIG *rig;
    rig_set_debug_level(RIG_DEBUG_ERR);
    rig = rig_init(RIG_MODEL_DUMMY);

    if (rig == NULL) { return 1; }

    printf("Offsets are OK (i.e. have not changed)\n");
    rig_cleanup(rig);

    if (rig_load_backend("icom") != RIG_OK
            || check_selectors(RIG_MODEL_DUMMY)
            || check_selectors(RIG_MODEL_IC9700))
    {
        return 1;
    }

    return rig_get_caps_int(RIG_MODEL_DUMMY, 999) != (uint64_t) - RIG_EINVAL
           || rig_get_function_ptr(RIG_MODEL_DUMMY, 999) != NULL;
}
