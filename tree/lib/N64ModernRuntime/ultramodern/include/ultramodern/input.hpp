#ifndef __ULTRAMODERN_INPUT_HPP__
#define __ULTRAMODERN_INPUT_HPP__

#include <cstdint>

namespace ultramodern {
    namespace input {
        enum class Device {
            None,
            Controller,
            // Mouse,
            // VRU,
        };

        enum class Pak {
            None,
            RumblePak,
            // ControllerPak,
            // TransferPak
        };

        struct connected_device_info_t {
            Device connected_device;
            Pak connected_pak;
        };

        struct callbacks_t {
            using poll_input_t = void(void);
            using get_input_t = bool(int controller_num, uint16_t* buttons, float* x, float* y);
            using set_rumble_t = void(int controller_num, bool rumble);
            using get_connected_device_info_t = connected_device_info_t(int controller_num);

            poll_input_t* poll_input;

            /**
             * Requests the state of the pressed buttons and the analog stick for the given `controller_num`.
             *
             * `controller_num` is zero-indexed, meaning 0 corresponds to the first controller.
             *
             * Returns `true` if was able to fetch the specified data, `false` otherwise and the parameter arguments are left untouched.
             */
            get_input_t* get_input;

            /**
             * Turns on or off rumbling for the specified controller.
             *
             * `controller_num` is zero-indexed, meaning 0 corresponds to the first controller.
             */
            set_rumble_t* set_rumble;

            /**
             * Returns the connected device info for the given `controller_num` (as in, the controller port of the console).
             *
             * `controller_num` is zero-indexed, meaning 0 corresponds to the first controller.
             */
            get_connected_device_info_t* get_connected_device_info;
        };

        void set_callbacks(const callbacks_t& callbacks);

        /**
         * One controller state in guest units: N64 button bits and the stick after the same conversion the guest's
         * controller read applies. These are the values that may enter an input tape or cross to another machine.
         */
        struct PadSample {
            uint16_t buttons;
            int8_t x;
            int8_t y;
        };

        /**
         * Samples the first `count` (0 to 4) host controllers once: calls `poll_input` once, then `get_input` for each.
         * A controller that does not respond yields {0, 0, 0}. Does not depend on osContInit/osContSetCh, does not
         * change what the guest reads through osContGetReadData, and reads the devices even while the guest's own reads
         * are served from a tape. It may block for as long as the host's input layer does (a device that comes or goes),
         * so call it from the thread that owns that layer, never from the thread that simulates.
         *
         * Returns `false` without polling when `count` is above 4, when `out` is null for a non-zero count, or when no
         * `get_input` callback is registered (the first `count` entries are then neutral).
         */
        bool sample_pads(unsigned count, PadSample* out) noexcept;

        /** Whether sample_pads can read anything (a `get_input` callback is registered). Touches no device and no lock. */
        bool can_sample_pads() noexcept;
    }
}

#endif
