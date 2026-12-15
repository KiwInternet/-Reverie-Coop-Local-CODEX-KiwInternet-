#ifndef REVERIE_COMPANION_CAMERA_H
#define REVERIE_COMPANION_CAMERA_H

#include <math.h>
#include <stdint.h>

enum { COMPANION_CAMERA_COUNT = 3, COMPANION_CAMERA_NO_OWNER = -1, COMPANION_CAMERA_FPS = 30 };

typedef struct CompanionCameraPacer {
    uint64_t deadline, last_frame;
} CompanionCameraPacer;

static int companion_camera_frame_due(CompanionCameraPacer *pacer, uint64_t frame,
                                      uint64_t ticks, uint64_t frequency) {
    if (!frame || frame == pacer->last_frame || !frequency) return 0;
    /* Scaling ticks by FPS keeps the 1/30-second period exact across frames. */
    const uint64_t now = ticks * COMPANION_CAMERA_FPS;
    const uint64_t lead = frequency * COMPANION_CAMERA_FPS / 500; /* 2 ms for frame jitter. */
    if (pacer->deadline && now + lead < pacer->deadline) return 0;
    if (!pacer->deadline) pacer->deadline = now;
    const uint64_t missed = (now + lead - pacer->deadline) / frequency;
    pacer->deadline += (missed + 1) * frequency;
    pacer->last_frame = frame;
    return 1;
}

typedef struct CompanionCameraInput {
    uint64_t order[COMPANION_CAMERA_COUNT];
    uint64_t sequence;
    unsigned held;
} CompanionCameraInput;

typedef struct CompanionCameraView {
    float eye[3];
    float target[3];
} CompanionCameraView;

typedef struct CompanionCameraOrbit {
    float yaw, pitch;
    int anchored;
} CompanionCameraOrbit;

static void companion_camera_project(float forward_x, float forward_z, float direction[4]) {
    const float right = direction[0];
    const float forward = direction[2];
    direction[0] = -right * forward_z + forward * forward_x;
    direction[2] = right * forward_x + forward * forward_z;
}

static void companion_camera_anchor(CompanionCameraOrbit *orbit, float yaw, const float offset[3]) {
    if (orbit->anchored || !isfinite(yaw) || !isfinite(offset[1])) return;
    const float horizontal = hypotf(offset[0], offset[2]);
    if (!isfinite(horizontal) || horizontal < 0.1f) return;
    orbit->yaw = yaw;
    orbit->pitch = atan2f(offset[1], horizontal);
    orbit->anchored = 1;
}

static float companion_camera_axis(short axis) {
    const float magnitude = fabsf((float)axis);
    const float scaled = fmaxf(0.0f, (magnitude - 8689.0f) / (32768.0f - 8689.0f));
    return copysignf(scaled, (float)axis);
}

static void companion_camera_orbit(CompanionCameraOrbit *orbit, short stick_x, short stick_y,
                                   float delta, float *yaw, float offset[3]) {
    const float horizontal = hypotf(offset[0], offset[2]);
    const float length = hypotf(horizontal, offset[1]);
    if (!isfinite(length) || length < 0.1f) return;
    const float x = companion_camera_axis(stick_x), y = companion_camera_axis(stick_y);
    if ((x != 0.0f || y != 0.0f) && delta > 0.0f && delta <= 0.25f) {
        companion_camera_anchor(orbit, *yaw, offset);
        if (!orbit->anchored) return;
        orbit->yaw = remainderf(orbit->yaw - x * 2.8f * delta, 6.2831853f);
        orbit->pitch = fminf(1.15f, fmaxf(-0.40f, orbit->pitch - y * 1.8f * delta));
    }
    if (orbit->anchored) {
        *yaw = orbit->yaw;
        offset[0] = length * cosf(orbit->pitch);
        offset[1] = length * sinf(orbit->pitch);
        offset[2] = 0.0f;
    }
}

static int companion_camera_owner(CompanionCameraInput *input, unsigned held, unsigned available) {
    int owner = COMPANION_CAMERA_NO_OWNER;
    for (unsigned i = 0; i < COMPANION_CAMERA_COUNT; ++i) {
        const unsigned bit = 1u << i;
        if ((held & bit) && !(input->held & bit)) input->order[i] = ++input->sequence;
        if ((held & available & bit) &&
            (owner == COMPANION_CAMERA_NO_OWNER || input->order[i] > input->order[owner]))
            owner = (int)i;
    }
    input->held = held;
    return owner;
}

static int companion_camera_view(CompanionCameraView *view, const float actor[3], float yaw,
                                 const float leader_offset[3], float aim_height) {
    const float distance = hypotf(leader_offset[0], leader_offset[2]);
    if (!isfinite(yaw) || !isfinite(distance) || distance < 0.1f ||
        !isfinite(leader_offset[1])) return 0;
    for (unsigned i = 0; i < 3; ++i)
        if (!isfinite(actor[i])) return 0;
    view->target[0] = actor[0];
    view->target[1] = actor[1] + (aim_height >= 1.25f && aim_height <= 2.5f ? aim_height : 1.65f);
    view->target[2] = actor[2];
    /* The native alternate camera places the eye on the +sin/+cos side of its target. */
    view->eye[0] = view->target[0] + sinf(yaw) * distance;
    view->eye[1] = view->target[1] + leader_offset[1];
    view->eye[2] = view->target[2] + cosf(yaw) * distance;
    return 1;
}

#endif
