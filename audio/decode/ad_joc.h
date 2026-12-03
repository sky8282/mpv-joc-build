#pragma once

#include <stdbool.h>

#include "options/m_option.h"

struct ad_joc_params {
    bool binaural;
    int output_mode;
    char *hrtf;
    char *layout;
    bool int24;
    int binaural_mode;
    double gain_db;
    int ctrl_port;
    int scene_port;
};

extern const struct m_sub_options ad_joc_conf;