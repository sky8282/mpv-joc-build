#pragma once

#include <stdbool.h>

#include "options/m_option.h"

struct ad_joc_params {
    bool binaural;      /* binaural (stereo) output; off uses speaker 2.0 */
    char *hrtf;         /* compiled .jochrtf file path */
    char *layout;       /* kept for option compatibility */
    bool int24;         /* quantise the output to the renderer's int24 rule */
    int binaural_mode;  /* JOC_BINAURAL_NEAR(1) / FAR(2) / MID(3) */
    double gain_db;
    int ctrl_port;      /* 127.0.0.1 UDP port for head-tracking & channel controls (0=off) */
    int scene_port;     /* 127.0.0.1 UDP port for 64-float 3D scene telemetry (0=off) */
};

extern const struct m_sub_options ad_joc_conf;