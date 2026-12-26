#include <cassert>
#include <cmath>

#include "ultramodern/input.hpp"
#include "ultramodern/ultra64.h"
#include "ultramodern/ultramodern.hpp"
#include "ultramodern/frame_step.hpp"
#include "ultramodern/checkpoint.hpp"
#include <array>
#include <algorithm>

#define PFS_ERR_NOPACK          1   // no device inserted
#define PFS_ERR_CONTRFAIL       4   // data transmission failure
#define PFS_ERR_INVALID         5   // invalid parameter or invalid file
#define PFS_ERR_DEVICE          11  // different type of device inserted

#define PFS_INITIALIZED         1
#define PFS_CORRUPTED           2
#define PFS_ID_BROKEN           4
#define PFS_MOTOR_INITIALIZED   8
#define PFS_GBPAK_INITIALIZED   16

static ultramodern::input::callbacks_t input_callbacks {};

void ultramodern::input::set_callbacks(const callbacks_t& callbacks) {
    input_callbacks = callbacks;
}

static std::chrono::high_resolution_clock::time_point input_poll_time;

static void update_poll_time() {
    input_poll_time = std::chrono::high_resolution_clock::now();
}

void ultramodern::measure_input_latency() {
#if 0
    printf("Delta: %ld micros\n", std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::high_resolution_clock::now() - input_poll_time));
#endif
}

#define MAXCONTROLLERS 4

#define CONT_NO_RESPONSE_ERROR 0x8

#define CONT_TYPE_NORMAL 0x0005
#define CONT_TYPE_MOUSE  0x0002
#define CONT_TYPE_VOICE  0x0100

static int max_controllers = 0;
static std::array<OSContPad, MAXCONTROLLERS> logical_read{};
static void capture_input(OSContPad* data);

// Checkpoint domain (class R): the logical controller latch read back by osContGetReadData in step mode.
static bool input_save(RDRAM_ARG std::vector<std::uint8_t>& blob, std::string&) {
    ultramodern::checkpoint::BlobWriter writer(blob);
    writer.put(max_controllers);
    for (const auto& pad : logical_read) { // field-wise: the struct has a padding byte
        writer.put(pad.button);
        writer.put(pad.stick_x);
        writer.put(pad.stick_y);
        writer.put(pad.err_no);
    }
    return true;
}
static void input_restore(RDRAM_ARG const std::vector<std::uint8_t>& blob) {
    ultramodern::checkpoint::BlobReader reader(blob);
    int controllers = 0;
    std::array<OSContPad, MAXCONTROLLERS> latch{};
    bool ok = reader.get(controllers);
    for (auto& pad : latch) ok = ok && reader.get(pad.button) && reader.get(pad.stick_x) && reader.get(pad.stick_y) && reader.get(pad.err_no);
    if (ok) {
        max_controllers = controllers;
        logical_read = latch;
    }
}
void ultramodern::checkpoint::register_input_domain() { register_domain({"controllers", input_save, input_restore, nullptr}); }

/* Plain controller */

static u16 get_controller_type(ultramodern::input::Device device_type) {
    switch (device_type) {
    case ultramodern::input::Device::None:
        return 0;

    case ultramodern::input::Device::Controller:
        return CONT_TYPE_NORMAL;

#if 0
    case ultramodern::input::Device::Mouse:
        return CONT_TYPE_MOUSE;

    case ultramodern::input::Device::VRU:
        return CONT_TYPE_VOICE;
#endif
    }

    return 0;
}

static void __osContGetInitData(u8* pattern, OSContStatus *data) {
    *pattern = 0x00;

    for (int controller = 0; controller < max_controllers; controller++) {
        ultramodern::input::connected_device_info_t device_info{};

        if (ultramodern::frame_step::enabled()) {
            device_info.connected_device = ultramodern::input::Device::Controller;
            device_info.connected_pak = ultramodern::input::Pak::None;
        } else if (input_callbacks.get_connected_device_info != nullptr) {
            device_info = input_callbacks.get_connected_device_info(controller);
        }

        if (device_info.connected_device != ultramodern::input::Device::None) {
            // Mark controller as present

            data[controller].type = get_controller_type(device_info.connected_device);
            data[controller].status = device_info.connected_pak != ultramodern::input::Pak::None;
            data[controller].err_no = 0x00;

            *pattern |= 1 << controller;
        }
        else {
            // Mark controller as not connected

            // Libultra doesn't write status or type for absent controllers
            data[controller].err_no = CONT_NO_RESPONSE_ERROR; // CHNL_ERR_NORESP >> 4
        }
    }
}

extern "C" s32 osContInit(RDRAM_ARG PTR(OSMesgQueue) mq, u8* bitpattern, PTR(OSContStatus) data_) {
    OSContStatus *data = TO_PTR(OSContStatus, data_);

    max_controllers = MAXCONTROLLERS;

    __osContGetInitData(bitpattern, data);

    return 0;
}

extern "C" s32 osContReset(RDRAM_ARG PTR(OSMesgQueue) mq, PTR(OSContStatus) data) {
    assert(false);
    return 0;
}

extern "C" s32 osContStartQuery(RDRAM_ARG PTR(OSMesgQueue) mq) {
    ultramodern::send_si_message();

    return 0;
}

extern "C" s32 osContStartReadData(RDRAM_ARG PTR(OSMesgQueue) mq) {
    // Served inputs (step mode with a tape or a rollback session): the guest's read touches no device, so it does not poll
    // either. The poll takes the host input layer's locks, which a device that comes or goes can hold for a long time, and
    // this is the thread that simulates.
    const bool served = ultramodern::frame_step::enabled() && ultramodern::frame_step::replay_inputs();
    if (!served && input_callbacks.poll_input != nullptr) {
        input_callbacks.poll_input();
    }
    update_poll_time();
    if (ultramodern::frame_step::enabled()) {
        logical_read = {};
        if (!ultramodern::frame_step::replay_inputs()) capture_input(logical_read.data());
    }

    ultramodern::send_si_message();

    return 0;
}

extern "C" s32 osContSetCh(RDRAM_ARG u8 ch) {
    max_controllers = std::min(ch, u8(MAXCONTROLLERS));

    return 0;
}

extern "C" void osContGetQuery(RDRAM_ARG PTR(OSContStatus) data_) {
    OSContStatus *data = TO_PTR(OSContStatus, data_);
    u8 pattern;

    __osContGetInitData(&pattern, data);
}

void convert_to_n64_range(float x, float y, int8_t& stick_x, int8_t& stick_y) {
    constexpr float PI = 3.14159265358979323846f;
    float magnitude = sqrtf(x * x + y * y);
    if (magnitude > 1.0f) {
        magnitude = 1.0f;
    }

    float angle = atan2f(y, x);
    float angle_modulo = fmodf(angle + 2.0f * PI, PI / 2.0f);
    if (angle_modulo > PI / 4.0f) {
        angle_modulo = PI / 2.0f - angle_modulo;
    }

    constexpr float r0 = 82.0f;
    constexpr float alpha = 1.39414574f;
    float square_radius = 1.0f;
    float n64_radius = r0 * sin(alpha) / (sin(PI - angle_modulo - alpha));
    float output_magnitude = magnitude * n64_radius / square_radius;
    stick_x = (int8_t)(cosf(angle) * output_magnitude);
    stick_y = (int8_t)(sinf(angle) * output_magnitude);
}

static void capture_input(OSContPad* data) {
    for (int controller = 0; controller < max_controllers; controller++) {
        uint16_t buttons = 0;
        float x = 0.0f;
        float y = 0.0f;
        bool got_response = false;

        if (input_callbacks.get_input != nullptr) {
            got_response = input_callbacks.get_input(controller, &buttons, &x, &y);
        }

        if (got_response) {
            convert_to_n64_range(x, y, data[controller].stick_x, data[controller].stick_y);

            data[controller].button = buttons;
            data[controller].err_no = 0;
        } else {
            if (ultramodern::frame_step::enabled()) data[controller] = {};
            else data[controller].err_no = CONT_NO_RESPONSE_ERROR;
        }
    }
}

bool ultramodern::input::can_sample_pads() noexcept {
    return input_callbacks.get_input != nullptr;
}

// One sample of the first `count` host controllers in guest units, for a session that owns the input (see input.hpp). The
// same callbacks and the same stick conversion as capture_input above, but independent of the guest's controller setup
// (max_controllers) and of the step-mode latch (logical_read), which it never touches.
bool ultramodern::input::sample_pads(unsigned count, PadSample* out) noexcept {
    if (count > MAXCONTROLLERS || (count != 0 && out == nullptr)) {
        return false;
    }
    for (unsigned controller = 0; controller < count; controller++) {
        out[controller] = {};
    }
    if (input_callbacks.get_input == nullptr) {
        return false;
    }
    if (input_callbacks.poll_input != nullptr) {
        input_callbacks.poll_input();
    }
    for (unsigned controller = 0; controller < count; controller++) {
        uint16_t buttons = 0;
        float x = 0.0f;
        float y = 0.0f;

        if (input_callbacks.get_input(static_cast<int>(controller), &buttons, &x, &y)) {
            convert_to_n64_range(x, y, out[controller].x, out[controller].y);
            out[controller].buttons = buttons;
        }
    }
    return true;
}

extern "C" void osContGetReadData(OSContPad *data) {
    if (ultramodern::frame_step::enabled()) {
        std::copy_n(logical_read.data(), max_controllers, data);
        return;
    }
    capture_input(data);
}

/* Rumble */

s32 osMotorInit(RDRAM_ARG PTR(OSMesgQueue) mq, PTR(OSPfs) pfs_, int channel) {
    OSPfs *pfs = TO_PTR(OSPfs, pfs_);

    // basic initialization performed regardless of connected/disconnected status
    pfs->queue = mq;
    pfs->channel = channel;
    pfs->activebank = 0xFF;
    pfs->status = 0;

    ultramodern::input::connected_device_info_t device_info{};
    if (ultramodern::frame_step::enabled()) {
        device_info.connected_device = ultramodern::input::Device::Controller;
        device_info.connected_pak = ultramodern::input::Pak::None;
    } else if (input_callbacks.get_connected_device_info != nullptr) {
        device_info = input_callbacks.get_connected_device_info(channel);
    }

    if (device_info.connected_device != ultramodern::input::Device::Controller) {
        return PFS_ERR_CONTRFAIL;
    }
    if (device_info.connected_pak == ultramodern::input::Pak::None) {
        return PFS_ERR_NOPACK;
    }
    if (device_info.connected_pak != ultramodern::input::Pak::RumblePak) {
        return PFS_ERR_DEVICE;
    }

    pfs->status = PFS_MOTOR_INITIALIZED;
    return 0;
}

s32 osMotorStop(RDRAM_ARG PTR(OSPfs) pfs) {
    return __osMotorAccess(PASS_RDRAM pfs, false);
}

s32 osMotorStart(RDRAM_ARG PTR(OSPfs) pfs) {
    return __osMotorAccess(PASS_RDRAM pfs, true);
}

s32 __osMotorAccess(RDRAM_ARG PTR(OSPfs) pfs_, s32 flag) {
    OSPfs *pfs = TO_PTR(OSPfs, pfs_);

    if (!(pfs->status & PFS_MOTOR_INITIALIZED)) {
        return PFS_ERR_INVALID;
    }

    // A frame that a rollback session simulates again (frame_step::hidden::muted) repeats the request of its first
    // simulation: the device is not told twice. The guest gets the same result either way.
    if (input_callbacks.set_rumble != nullptr && !ultramodern::frame_step::hidden::muted()) {
        input_callbacks.set_rumble(pfs->channel, flag);
    }

    return 0;
}

