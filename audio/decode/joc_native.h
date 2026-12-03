#ifndef JOC_NATIVE_H
#define JOC_NATIVE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define JOC_SCENE_FLOATS 64
#define JOC_MODE_SPEAKER   0u
#define JOC_MODE_BINAURAL  1u
#define JOC_MODE_OBJECTS16 2u

typedef struct JocStream JocStream;

typedef struct JocStatus {
    uint64_t frames_in;
    uint64_t frames_out;
    uint64_t samples_in;
    uint64_t samples_out;
    uint32_t output_channels;
    uint32_t missing_joc_frames;
    uint32_t objects_clamped_frames;
    uint32_t chanmap_pair_mismatch_frames;
    uint32_t bed_mask_mismatch_frames;
    uint32_t oamd_payloads;
    double peak;
    uint64_t over_unity;
    uint64_t non_finite;
    uint32_t ended;
    uint32_t buffered_frames;
    uint32_t tail_capacity;
} JocStatus;

uint32_t joc_version(void);
const uint8_t *joc_error_ptr(void);
size_t joc_error_len(void);
const char *joc_last_error_cstr(void);

JocStream *joc_open(uint32_t mode,
                    double gain_db,
                    uint32_t profile,
                    uint32_t object_delay,
                    double tail_seconds,
                    const uint8_t *hrtf,
                    size_t hrtf_len);

JocStream *joc_open_ex(uint32_t mode,
                       double gain_db,
                       uint32_t profile,
                       uint32_t object_delay,
                       double tail_seconds,
                       const uint8_t *hrtf,
                       size_t hrtf_len,
                       const char *layout);

JocStream *joc_open_file(uint32_t mode,
                         double gain_db,
                         uint32_t profile,
                         uint32_t object_delay,
                         double tail_seconds,
                         const char *hrtf_path);

JocStream *joc_open_file_ex(uint32_t mode,
                            double gain_db,
                            uint32_t profile,
                            uint32_t object_delay,
                            double tail_seconds,
                            const char *hrtf_path,
                            const char *layout);

uint32_t joc_output_channels(const JocStream *stream);
const char *joc_chmap_cstr(const JocStream *stream);

void joc_close(JocStream *stream);
int32_t joc_reset(JocStream *stream);
int32_t joc_push_eac3(JocStream *stream, const uint8_t *data, size_t len);
int32_t joc_push_pcm(JocStream *stream, const float *pcm, size_t frames, size_t channels);
int32_t joc_pull(JocStream *stream, float *out, size_t max_frames);
int32_t joc_set_gain(JocStream *stream, double gain_db);
int32_t joc_set_controls(JocStream *stream,
                         double yaw,
                         double pitch,
                         double roll,
                         double x,
                         double y,
                         double z,
                         double focus,
                         double height,
                         const float *gains);
int32_t joc_scene(JocStream *stream, float *out);
int32_t joc_flush_pending(JocStream *stream);
int32_t joc_buffered(JocStream *stream);
int32_t joc_flush(JocStream *stream);
int32_t joc_status(JocStream *stream, JocStatus *out);

#ifdef __cplusplus
}
#endif

#endif /* JOC_NATIVE_H */