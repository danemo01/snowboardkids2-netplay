// ultramodern::input::sample_pads (live-input stage, fixture F1): for a table of fake device states the samples equal, byte
// for byte, what the guest reads through osContStartReadData + osContGetReadData on the non-replay step path. Also: the
// sample does not depend on osContInit / osContSetCh, it never changes the guest-visible latch, it still reads the devices
// when the guest's own reads are served from a tape, and its refusals. Only ultramodern/src/input.cpp is linked; the
// frame-step mode flags, the SI message and the checkpoint registry are fakes.
#include "ultramodern/checkpoint.hpp"
#include "ultramodern/frame_step.hpp"
#include "ultramodern/input.hpp"
#include "ultramodern/ultramodern.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {
struct Device { bool responds; std::uint16_t buttons; float x, y; };
struct Fake {
    bool step = true, replay = false, muted = false;
    std::array<Device, 4> devices{};
    unsigned polls = 0, reads = 0, si_messages = 0;
    std::array<unsigned, 4> reads_of{};
    std::vector<std::pair<int, bool>> rumble; // what the device was told: controller, on
} fake;
void set_rumble(int controller, bool on) { fake.rumble.push_back({controller, on}); }
ultramodern::input::connected_device_info_t device_info(int) {
    return {ultramodern::input::Device::Controller, ultramodern::input::Pak::RumblePak};
}
void poll_input() { ++fake.polls; }
bool get_input(int controller, std::uint16_t* buttons, float* x, float* y) {
    if (controller < 0 || controller >= 4) throw std::runtime_error("get_input called for a controller outside 0..3");
    ++fake.reads;
    ++fake.reads_of[static_cast<std::size_t>(controller)];
    const Device& device = fake.devices[static_cast<std::size_t>(controller)];
    if (!device.responds) return false; // the arguments are left untouched, as the callback contract says
    *buttons = device.buttons; *x = device.x; *y = device.y;
    return true;
}
} // namespace

bool ultramodern::frame_step::enabled() noexcept { return fake.step; }
bool ultramodern::frame_step::replay_inputs() noexcept { return fake.replay; }
bool ultramodern::frame_step::hidden::muted() noexcept { return fake.muted; }
void ultramodern::send_si_message() { ++fake.si_messages; }
void ultramodern::checkpoint::register_domain(const Domain&) {}

namespace {
using ultramodern::input::PadSample;
using ultramodern::input::sample_pads;
constexpr std::uint32_t ram_base = 0x80000000u;
std::vector<std::uint8_t> ram(0x1000);
std::uint8_t* rdram = ram.data();
constexpr PTR(OSContStatus) status_address = static_cast<PTR(OSContStatus)>(ram_base + 0x100u);

void require(bool condition, const std::string& message) { if (!condition) throw std::runtime_error(message); }

// What the guest sees for the current fake devices on the step path: one osContStartReadData, then osContGetReadData.
std::array<OSContPad, 4> guest_read() {
    std::array<OSContPad, 4> pads;
    std::memset(pads.data(), 0xEE, sizeof pads);
    osContStartReadData(rdram, NULLPTR);
    osContGetReadData(pads.data());
    return pads;
}
std::string describe(const Device& device) {
    return device.responds ? "buttons " + std::to_string(device.buttons) + " stick (" + std::to_string(device.x) + ", " + std::to_string(device.y) + ")"
                           : std::string("no response");
}

// The table: corners, axes, beyond the unit circle, values around the octagon's vertices, a silent controller, and a
// deterministic pseudo-random fill.
std::vector<std::array<Device, 4>> table() {
    std::vector<std::array<Device, 4>> rows;
    const float sticks[][2] = {{0, 0}, {1, 0}, {-1, 0}, {0, 1}, {0, -1}, {1, 1}, {-1, -1}, {1, -1}, {-1, 1}, {0.5f, 0.5f}, {-0.25f, 0.75f},
                               {2.0f, 0}, {0, -3.5f}, {1.5f, 1.5f}, {0.7071f, 0.7071f}, {-0.7071f, 0.7071f}, {0.001f, -0.001f}, {0.05f, 0},
                               {0.999f, 0.04f}, {-0.3f, -0.95f}, {1e-9f, 1e-9f}, {0.92388f, 0.38268f}, {0.38268f, -0.92388f}};
    const std::uint16_t buttons[] = {0x0000, 0xFFFF, 0x8000, 0x4000, 0x1000, 0x0020, 0x0010, 0x0F00, 0x000F, 0xA5A5};
    std::size_t index = 0;
    for (const auto& stick : sticks) {
        std::array<Device, 4> row{};
        for (std::size_t pad = 0; pad < 4; ++pad) {
            const auto& other = sticks[(index + pad * 7) % (sizeof sticks / sizeof sticks[0])];
            row[pad] = {true, buttons[(index + pad) % (sizeof buttons / sizeof buttons[0])], pad == 0 ? stick[0] : other[0], pad == 0 ? stick[1] : other[1]};
        }
        row[index % 4].responds = index % 5 != 0; // every fifth row has one silent controller
        rows.push_back(row);
        ++index;
    }
    std::uint32_t state = 0x5EED1234u;
    const auto next = [&] { state = state * 1664525u + 1013904223u; return state >> 8; };
    for (int count = 0; count < 400; ++count) {
        std::array<Device, 4> row{};
        for (auto& device : row) {
            device.responds = next() % 16 != 0;
            device.buttons = static_cast<std::uint16_t>(next());
            device.x = static_cast<float>(static_cast<int>(next() % 2401) - 1200) / 1000.0f; // -1.2 .. 1.2
            device.y = static_cast<float>(static_cast<int>(next() % 2401) - 1200) / 1000.0f;
        }
        rows.push_back(row);
    }
    return rows;
}

void parity(const std::vector<std::array<Device, 4>>& rows, const char* phase) {
    std::size_t nonzero_sticks = 0;
    for (std::size_t row = 0; row < rows.size(); ++row) {
        fake.devices = rows[row];
        const unsigned polls = fake.polls;
        const auto guest = guest_read();
        require(fake.polls == polls + 1, "the guest read path did not poll exactly once");
        std::array<PadSample, 4> sample;
        std::memset(sample.data(), 0xDD, sizeof sample);
        require(sample_pads(4, sample.data()), "sample_pads refused four controllers");
        require(fake.polls == polls + 2, "sample_pads did not poll exactly once");
        for (std::size_t pad = 0; pad < 4; ++pad) {
            const std::string where = std::string(phase) + " row " + std::to_string(row) + " pad " + std::to_string(pad) + " (" + describe(rows[row][pad]) + ")";
            require(sample[pad].buttons == guest[pad].button && sample[pad].x == guest[pad].stick_x && sample[pad].y == guest[pad].stick_y,
                    where + ": sample {" + std::to_string(sample[pad].buttons) + "," + std::to_string(sample[pad].x) + "," + std::to_string(sample[pad].y) +
                    "} differs from the guest read {" + std::to_string(guest[pad].button) + "," + std::to_string(guest[pad].stick_x) + "," +
                    std::to_string(guest[pad].stick_y) + "}");
            require(guest[pad].err_no == 0, where + ": the step path reported a controller error");
            if (!rows[row][pad].responds)
                require(sample[pad].buttons == 0 && sample[pad].x == 0 && sample[pad].y == 0, where + ": a silent controller did not sample as neutral");
            if (sample[pad].x != 0 || sample[pad].y != 0) ++nonzero_sticks;
        }
    }
    require(nonzero_sticks > rows.size(), std::string(phase) + ": the table hardly moved a stick; the comparison would be vacuous");
}

void cases() {
    const auto rows = table();
    ultramodern::input::set_callbacks({poll_input, get_input, nullptr, nullptr});

    // Before the guest has initialised its controllers (osContInit sets the count the guest path uses): the sampler
    // already reads all four devices.
    fake.devices = rows[1];
    std::array<PadSample, 4> early{};
    require(sample_pads(4, early.data()) && fake.reads == 4, "sample_pads before osContInit did not read four devices");
    require(early[0].buttons == rows[1][0].buttons && (early[0].x != 0 || early[0].y != 0), "sample_pads before osContInit returned nothing");

    std::uint8_t pattern = 0;
    osContInit(rdram, NULLPTR, &pattern, status_address);
    require(pattern == 0x0F, "the step profile does not present four controllers");
    parity(rows, "four channels");

    // The guest narrows its own reads to two channels; the sampler is not affected, and the parity holds for those two.
    osContSetCh(rdram, 2);
    fake.devices = rows[3];
    std::array<PadSample, 4> wide{};
    require(sample_pads(4, wide.data()), "sample_pads refused after osContSetCh(2)");
    require(wide[2].buttons == rows[3][2].buttons && wide[3].buttons == rows[3][3].buttons, "osContSetCh narrowed the sampler");
    osContSetCh(rdram, 4);

    // Fewer controllers: only those are read and written.
    for (unsigned count = 0; count <= 4; ++count) {
        fake.devices = rows[2];
        fake.reads_of = {};
        std::array<PadSample, 4> part;
        std::memset(part.data(), 0x77, sizeof part);
        const unsigned polls = fake.polls;
        require(sample_pads(count, part.data()), "sample_pads refused a count within 0..4");
        require(fake.polls == polls + 1, "a partial sample did not poll once");
        for (unsigned pad = 0; pad < 4; ++pad) {
            require(fake.reads_of[pad] == (pad < count ? 1u : 0u), "a partial sample read the wrong controllers");
            if (pad >= count) require(part[pad].buttons == 0x7777, "a partial sample wrote beyond its count");
        }
    }

    // The sample never touches the guest-visible latch: after the guest has latched one state, sampling another state
    // leaves what osContGetReadData returns unchanged.
    fake.devices = rows[5];
    const auto latched = guest_read();
    fake.devices = rows[9];
    std::array<PadSample, 4> other{};
    require(sample_pads(4, other.data()), "sample_pads refused");
    std::array<OSContPad, 4> again;
    osContGetReadData(again.data());
    for (std::size_t pad = 0; pad < 4; ++pad)
        require(again[pad].button == latched[pad].button && again[pad].stick_x == latched[pad].stick_x && again[pad].stick_y == latched[pad].stick_y &&
                again[pad].err_no == latched[pad].err_no, "sample_pads changed the guest's controller latch");
    require(fake.si_messages != 0, "the guest read path sent no SI message");
    const unsigned messages = fake.si_messages;
    require(sample_pads(4, other.data()) && fake.si_messages == messages, "sample_pads sent an SI message");

    // Served inputs (tape replay, rollback session): the guest's own read no longer touches the devices, and does not poll the
    // host's input layer either (its locks must never be taken by the thread that simulates); the sampler does both.
    fake.replay = true;
    fake.devices = rows[7];
    fake.reads = 0;
    const unsigned served_polls = fake.polls;
    const auto served = guest_read();
    require(fake.reads == 0, "the served guest path read a device");
    require(fake.polls == served_polls, "the served guest path polled the host's input layer");
    for (const auto& pad : served) require(pad.button == 0 && pad.stick_x == 0 && pad.stick_y == 0, "the served guest latch is not neutral");
    std::array<PadSample, 4> live{};
    require(sample_pads(4, live.data()) && fake.reads == 4 && fake.polls == served_polls + 1, "sample_pads did not poll and read the devices while inputs are served");
    fake.replay = false;
    const auto reference = guest_read();
    for (std::size_t pad = 0; pad < 4; ++pad)
        require(live[pad].buttons == reference[pad].button && live[pad].x == reference[pad].stick_x && live[pad].y == reference[pad].stick_y,
                "the sample taken while inputs are served differs from the device state");

    // Refusals: more than four controllers, a null buffer, no get_input callback. Nothing is polled or written.
    std::array<PadSample, 5> many;
    std::memset(many.data(), 0x33, sizeof many);
    unsigned polls = fake.polls;
    require(!sample_pads(5, many.data()) && fake.polls == polls && many[0].buttons == 0x3333 && many[4].buttons == 0x3333, "five controllers were accepted");
    require(!sample_pads(4, nullptr) && fake.polls == polls, "a null buffer was accepted");
    require(ultramodern::input::can_sample_pads(), "can_sample_pads denies a registered get_input callback");
    ultramodern::input::set_callbacks({poll_input, nullptr, nullptr, nullptr});
    std::memset(many.data(), 0x33, sizeof many);
    require(!sample_pads(4, many.data()) && fake.polls == polls, "sampling without a get_input callback was accepted");
    require(!ultramodern::input::can_sample_pads() && fake.polls == polls, "can_sample_pads is wrong without a get_input callback, or it polled");
    for (std::size_t pad = 0; pad < 4; ++pad)
        require(many[pad].buttons == 0 && many[pad].x == 0 && many[pad].y == 0, "a refused sample for lack of a callback is not neutral");
    // No poll callback is not an error.
    ultramodern::input::set_callbacks({nullptr, get_input, nullptr, nullptr});
    fake.devices = rows[4];
    polls = fake.polls;
    require(sample_pads(4, many.data()) && fake.polls == polls && many[1].buttons == rows[4][1].buttons, "sampling without a poll callback failed");
    ultramodern::input::set_callbacks({poll_input, get_input, nullptr, nullptr});
    parity(rows, "after the refusals");
}

// The rumble motor: a request from a frame that is simulated for the first time reaches the device; the same request from a
// re-simulated frame (frame_step::hidden::muted) does not, and the guest gets the same result in both cases.
void rumble() {
    constexpr PTR(OSPfs) pfs_address = static_cast<PTR(OSPfs)>(ram_base + 0x400u);
    using Told = std::vector<std::pair<int, bool>>;
    ultramodern::input::set_callbacks({poll_input, get_input, set_rumble, device_info});
    std::memset(TO_PTR(OSPfs, pfs_address), 0, sizeof(OSPfs));
    require(osMotorStart(rdram, pfs_address) != 0 && fake.rumble.empty(), "a motor that was never initialised reached the device");
    // In step mode the virtual controllers have no pak, so the motor is initialised the way a normal run does it.
    require(osMotorInit(rdram, NULLPTR, pfs_address, 2) != 0, "a virtual step-mode controller reported a rumble pak");
    fake.step = false;
    require(osMotorInit(rdram, NULLPTR, pfs_address, 2) == 0, "osMotorInit refused a rumble pak");
    fake.step = true;
    require(osMotorStart(rdram, pfs_address) == 0 && fake.rumble == Told{{2, true}}, "a first simulation did not start the motor");
    fake.muted = true;
    require(osMotorStop(rdram, pfs_address) == 0 && osMotorStart(rdram, pfs_address) == 0 && fake.rumble == Told{{2, true}},
            "a re-simulated frame reached the motor, or saw another result");
    fake.muted = false;
    require(osMotorStop(rdram, pfs_address) == 0 && fake.rumble == (Told{{2, true}, {2, false}}), "a first simulation did not stop the motor");
    ultramodern::input::set_callbacks({poll_input, get_input, nullptr, device_info});
    require(osMotorStart(rdram, pfs_address) == 0 && fake.rumble.size() == 2, "a frontend without rumble is an error for the guest");
}
} // namespace

int main() {
    try {
        cases();
        rumble();
        std::cout << "sample_pads tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "sample_pads test failed: " << error.what() << '\n';
        return 1;
    }
}
