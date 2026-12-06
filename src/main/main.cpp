// Dinosaur Planet's recompilation on RecompFrontend: its launcher (Load ROM, Start Game), settings menus, input and RT64
// render context. The natives the patches call are recomp_api.cpp, the settings config.cpp.

#include <cstdio>
#include "crash_report.h"
#include <cstring>
#include <cassert>
#include <vector>
#include <array>
#include <string>
#include <stdexcept>
#include <cinttypes>
#include <filesystem>
#include <chrono>
#include <atomic>

#ifndef __EMSCRIPTEN__
#include "nfd.h" // a browser has no native file dialogs; RecompFrontend asks the page instead
#endif

#include "ultramodern/ultra64.h"
#include "ultramodern/ultramodern.hpp"

#define SDL_MAIN_HANDLED
#ifdef _WIN32
#include "SDL.h"
#else
#include "SDL2/SDL.h"
#include "SDL2/SDL_syswm.h"
#undef None
#undef Status
#undef LockMask
#undef ControlMask
#undef Success
#undef Always
#endif

#include "recompui/recompui.h"
#include "recompui/program_config.h"
#include "recompui/renderer.h"
#include "recompui/config.h"
#include "util/file.h"
#ifdef __EMSCRIPTEN__
#include "audio_output.h"
#include <emscripten.h>
#endif
#include "recompinput/input_events.h"
#include "recompinput/recompinput.h"
#include "recompinput/profiles.h"

#include "dino.h"
#include "librecomp/game.hpp"
#include "librecomp/mods.hpp"
#include "librecomp/helpers.hpp"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <timeapi.h>
#include "SDL_syswm.h"
#endif

#include "icon_bytes.h"
#if defined(__linux__)
#include "window_icon_bmp.h"
#endif

const std::string version_string = "0.1.5";

template<typename... Ts>
void exit_error(const char* str, Ts ...args) {
    ((void)fprintf(stderr, str, args), ...);
    assert(false);
    ultramodern::error_handling::quick_exit(__FILE__, __LINE__, __FUNCTION__);
}

ultramodern::gfx_callbacks_t::gfx_data_t create_gfx() {
    SDL_SetHint(SDL_HINT_WINDOWS_DPI_AWARENESS, "permonitorv2");
    SDL_SetHint(SDL_HINT_GAMECONTROLLER_USE_BUTTON_LABELS, "0");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS4_RUMBLE, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS5_RUMBLE, "1");
    SDL_SetHint(SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");

    // Emscripten's SDL2 is built without haptics, and asking for them there fails the whole call, gamepads with it.
#ifdef __EMSCRIPTEN__
    const Uint32 sdl_subsystems = SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER | SDL_INIT_JOYSTICK;
#else
    const Uint32 sdl_subsystems = SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER | SDL_INIT_JOYSTICK | SDL_INIT_HAPTIC;
#endif
    if (SDL_Init(sdl_subsystems) < 0) {
        exit_error("Failed to initialize SDL2: %s\n", SDL_GetError());
    }

    fprintf(stdout, "SDL Video Driver: %s\n", SDL_GetCurrentVideoDriver());
    return {};
}

// The game is one player's: port 1 has a controller, any pad or the keyboard, with a Rumble Pak in it, which the game
// looks for (func_80014558 queries the controllers, then osMotorInit). Its saves are on Flash, not a Controller Pak.
ultramodern::input::connected_device_info_t get_connected_device_info(int controller_num) {
    if (recompinput::players::is_single_player_mode() || recompinput::players::get_player_is_assigned(controller_num)) {
        if (controller_num == 0) {
            return ultramodern::input::connected_device_info_t{
                .connected_device = ultramodern::input::Device::Controller,
                .connected_pak = ultramodern::input::Pak::RumblePak,
            };
        }
    }

    return ultramodern::input::connected_device_info_t{
        .connected_device = ultramodern::input::Device::None,
        .connected_pak = ultramodern::input::Pak::None,
    };
}

SDL_Window* window;
// --window <w>x<h>: the size the window opens at.
static int window_width = 1600;
static int window_height = 1200;

ultramodern::renderer::WindowHandle create_window(ultramodern::gfx_callbacks_t::gfx_data_t) {
    uint32_t flags = SDL_WINDOW_RESIZABLE;

#if defined(__APPLE__)
    flags |= SDL_WINDOW_METAL;
#elif defined(RT64_SDL_WINDOW_VULKAN)
    flags |= SDL_WINDOW_VULKAN;
#endif

    window = SDL_CreateWindow(std::string{ dino::program_name }.c_str(), SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
        window_width, window_height, flags);
    if (window == nullptr) {
        exit_error("Failed to create window: %s\n", SDL_GetError());
    }

#if defined(__linux__)
    // On Windows SDL gives the window the executable's icon (icons/app.rc). Elsewhere the window has none until it is
    // given one: icons/icon.bmp, built in (CMakeLists.txt; tools/icon.py makes it).
    if (SDL_Surface* icon = SDL_LoadBMP_RW(SDL_RWFromConstMem(window_icon_bmp, (int)window_icon_bmp_size), 1)) {
        SDL_SetWindowIcon(window, icon);
        SDL_FreeSurface(icon);
    }
#endif

    SDL_SysWMinfo wmInfo;
    SDL_VERSION(&wmInfo.version);
    SDL_GetWindowWMInfo(window, &wmInfo);

#if defined(_WIN32)
    return ultramodern::renderer::WindowHandle{ wmInfo.info.win.window, GetCurrentThreadId() };
#elif defined(__linux__) || defined(__ANDROID__) || defined(__EMSCRIPTEN__)
    // In a browser the window is the page's canvas, sized by the page.
    return ultramodern::renderer::WindowHandle{ window };
#elif defined(__APPLE__)
    SDL_MetalView view = SDL_Metal_CreateView(window);
    return ultramodern::renderer::WindowHandle{ wmInfo.info.cocoa.window, SDL_Metal_GetLayer(view) };
#else
    static_assert(false && "Unimplemented");
#endif
}

void update_gfx(void*) {
    recompinput::handle_events();
}

static SDL_AudioCVT audio_convert;
static SDL_AudioDeviceID audio_device = 0;

// Samples come in at the game's rate and go out at the device's, both stereo floats.
static uint32_t sample_rate = 48000;
static uint32_t output_sample_rate = 48000;
constexpr uint32_t input_channels = 2;
static uint32_t output_channels = 2;

// A few frames of each buffer are repeated at the start of the next, so the resampler has context across buffers,
// and the frames they turn into are dropped again.
constexpr uint32_t duplicated_input_frames = 4;
static uint32_t discarded_output_frames;

constexpr uint32_t bytes_per_frame = input_channels * sizeof(float);

// The page plays through N64Recomp-browser's audio output (frontend/audio_output.h), not SDL's queue: Emscripten's
// SDL2 plays from the page's thread, where WebGPU's work runs, and its sound broke up whenever that thread was busy.
// Both take and count whole output frames.
#ifdef __EMSCRIPTEN__
static uint64_t get_queued_audio_bytes() {
    return uint64_t(n64recomp_browser::audio::queued_frames()) * output_channels * sizeof(float);
}

static void queue_audio(const float* samples, uint32_t byte_count) {
    n64recomp_browser::audio::queue(samples, byte_count / (output_channels * sizeof(float)));
}
#else
static uint64_t get_queued_audio_bytes() {
    return SDL_GetQueuedAudioSize(audio_device);
}

static void queue_audio(const float* samples, uint32_t byte_count) {
    SDL_QueueAudio(audio_device, samples, byte_count);
}
#endif

void queue_samples(int16_t* audio_data, size_t sample_count) {
    static std::vector<float> swap_buffer;
    static std::array<float, duplicated_input_frames * input_channels> duplicated_sample_buffer;

    size_t resampled_sample_count = sample_count + duplicated_input_frames * input_channels;
    size_t max_sample_count = std::max(resampled_sample_count, resampled_sample_count * audio_convert.len_mult);
    if (max_sample_count > swap_buffer.size()) {
        swap_buffer.resize(max_sample_count);
    }

    for (size_t i = 0; i < duplicated_input_frames * input_channels; i++) {
        swap_buffer[i] = duplicated_sample_buffer[i];
    }

    // The game's samples are 16-bit, its channels in order; the Sound tab's main volume scales them.
    float cur_main_volume = recompui::config::sound::get_main_volume() / 100.0f;
    for (size_t i = 0; i < sample_count; i += input_channels) {
        swap_buffer[i + 0 + duplicated_input_frames * input_channels] = audio_data[i + 0] * (1.0f / 32768.0f) * cur_main_volume;
        swap_buffer[i + 1 + duplicated_input_frames * input_channels] = audio_data[i + 1] * (1.0f / 32768.0f) * cur_main_volume;
    }

    assert(sample_count > duplicated_input_frames * input_channels);
    for (size_t i = 0; i < duplicated_input_frames * input_channels; i++) {
        duplicated_sample_buffer[i] = swap_buffer[i + sample_count];
    }

    audio_convert.buf = reinterpret_cast<Uint8*>(swap_buffer.data());
    audio_convert.len = (sample_count + duplicated_input_frames * input_channels) * sizeof(swap_buffer[0]);

    if (SDL_ConvertAudio(&audio_convert) < 0) {
        printf("Error using SDL audio converter: %s\n", SDL_GetError());
        throw std::runtime_error("Error using SDL audio converter");
    }

    uint64_t cur_queued_microseconds = get_queued_audio_bytes() / (output_channels * sizeof(float)) * 1000000 / output_sample_rate;
    uint32_t num_bytes_to_queue = audio_convert.len_cvt - output_channels * discarded_output_frames * sizeof(swap_buffer[0]);
    float* samples_to_queue = swap_buffer.data() + output_channels * discarded_output_frames / 2;

    // With more than 100 ms queued (the window was dragged, a slow boot), drop samples to catch up, whole frames only:
    // SDL's queue is a byte stream, so a part of one would put every sample queued after it out of step, read as noise.
    uint32_t skip_factor = cur_queued_microseconds / 100000;
    if (skip_factor != 0) {
        uint32_t skip_ratio = 1 << skip_factor;
        uint32_t output_frame_bytes = output_channels * sizeof(swap_buffer[0]);
        num_bytes_to_queue = num_bytes_to_queue / skip_ratio / output_frame_bytes * output_frame_bytes;
        for (size_t i = 0; i < num_bytes_to_queue / (output_channels * sizeof(swap_buffer[0])); i++) {
            samples_to_queue[2 * i + 0] = samples_to_queue[2 * skip_ratio * i + 0];
            samples_to_queue[2 * i + 1] = samples_to_queue[2 * skip_ratio * i + 1];
        }
    }

    queue_audio(samples_to_queue, num_bytes_to_queue);
}

// What osAiGetLength reads: the frames queued, less a retrace's worth, so that the game makes enough to cover a late
// one.
size_t get_frames_remaining() {
    constexpr float buffer_offset_frames = 1.0f;
    uint64_t buffered_byte_count = get_queued_audio_bytes();
    buffered_byte_count = buffered_byte_count * 2 * sample_rate / output_sample_rate / output_channels;
    uint32_t frames_per_vi = (sample_rate / 60);
    if (buffered_byte_count > (buffer_offset_frames * bytes_per_frame * frames_per_vi)) {
        buffered_byte_count -= (buffer_offset_frames * bytes_per_frame * frames_per_vi);
    }
    else {
        buffered_byte_count = 0;
    }
    return static_cast<uint32_t>(buffered_byte_count / bytes_per_frame);
}

void update_audio_converter() {
    if (SDL_BuildAudioCVT(&audio_convert, AUDIO_F32, input_channels, sample_rate, AUDIO_F32, output_channels, output_sample_rate) < 0) {
        printf("Error creating SDL audio converter: %s\n", SDL_GetError());
        throw std::runtime_error("Error creating SDL audio converter");
    }
    discarded_output_frames = duplicated_input_frames * output_sample_rate / sample_rate;
}

void set_frequency(uint32_t freq) {
    sample_rate = freq;
    update_audio_converter();
}

void reset_audio(uint32_t output_freq) {
#ifdef __EMSCRIPTEN__
    output_freq = n64recomp_browser::audio::open(output_channels);
#else
    SDL_AudioSpec spec_desired{
        .freq = (int)output_freq,
        .format = AUDIO_F32,
        .channels = (Uint8)output_channels,
        .silence = 0,
        .samples = 0x100, // small, for the latency of SDL's own buffering
        .padding = 0,
        .size = 0,
        .callback = nullptr,
        .userdata = nullptr
    };

    audio_device = SDL_OpenAudioDevice(nullptr, false, &spec_desired, nullptr, 0);
    if (audio_device == 0) {
        // Said in a message box too: the release is a windowed program, with no console for stderr, so without one it
        // would close without a word on a system with no audio device.
        std::string message = std::string("No audio device could be found. Please make sure an audio device is "
            "available.\nError opening audio device: ") + SDL_GetError();
        ultramodern::error_handling::message_box(message.c_str());
        exit_error("SDL error opening audio device: %s\n", SDL_GetError());
    }
    SDL_PauseAudioDevice(audio_device, 0);
#endif

    output_sample_rate = output_freq;
    update_audio_converter();
}

// The audio microcode, recompiled by RSPRecomp from aspMain.us.toml (tools/recompile.sh). Graphics tasks go to RT64.
extern RspUcodeFunc aspMain_run;

RspUcodeFunc* get_rsp_microcode(const OSTask* task) {
    switch (task->t.type) {
    case M_AUDTASK:
        return aspMain_run;
    default:
        fprintf(stderr, "Unknown task: %" PRIu32 "\n", task->t.type);
        return nullptr;
    }
}

extern "C" void recomp_entrypoint(uint8_t* rdram, recomp_context* ctx);
gpr get_entrypoint_address();

std::vector<recomp::GameEntry> supported_games = {
    {
        // XXH3 of Dinosaur Planet's December 2000 prototype, MD5 49f7bb346ade39d1915c22e090ffd748.
        .rom_hash = 0xb231a00966be1430ULL,
        .internal_name = "DINO PLANET",
        .display_name = "Dinosaur Planet (prototype)",
        .game_id = u8"dinoplanet.n64.proto.2000-12",
        .mod_game_id = "dinoplanet",
        // The game saves to the cartridge's Flash (libultra's osFlash calls, from the DLL that saves: tools/gen_syms.py).
        .save_type = recomp::SaveType::Flashram,
        .thumbnail_bytes = std::span<const char>(icon_bytes),
        .is_enabled = true,
        .entrypoint_address = get_entrypoint_address(),
        .entrypoint = recomp_entrypoint,
    },
};

// The game's threads by id: libultra's managers and the game's own, numbered as it creates them.
static std::string game_thread_name(const OSThread* t) {
    return "[Game] " + std::to_string(t->id) + " (priority " + std::to_string(t->priority) + ")";
}

// --input <file> (development): scripted port 1 input for unattended runs. Each line is
// "<seconds> <buttons hex> [x y [camera_x camera_y]]", seconds counted from the game's first input read, camera_x and
// camera_y the right stick the free camera reads, and the last line whose time has passed is held. Lines starting with
// # are comments. A line "sync <bit hex>" counts the lines after it from the moment the game first sets that bit to a
// value other than 0 (us.toml's hook on func_80014670), and holds them until then: a script that plays on after a
// sequence or a fight starts its next part when the game gets there, however long a busy host took. "sync next <bit
// hex>" waits instead for the bit's next set to a value other than 0 once the part before it has started, for a bit the
// game sets again and again (a fight's round, a counter), and "sync near <object id hex> <x> <z> <reach>" for a drawn
// object of that id to come within reach of that place once the part before has started (an enemy that runs a path,
// for a press timed to where it is; 0 for the player, as a script waits for a walk's end), and "sync act <object id hex> <act>" for a drawn object of that id to be in that
// act of its state machine (dll18's, state +0x26C: an enemy's attack or pause, which then runs as long as its
// animation does), and "sync state <object id hex> <x> <z> <reach> <offset hex> <mask hex> <value hex>" for a drawn
// object of that id within reach of that place to hold that value under the mask in that byte of its state (obj+0xB8: a
// laser's beam going off, for a crossing timed to it), and "sync hour <from> <to>" for the game's time of day to be from
// one hour to the other (over midnight where the first is the later), once the part before has started: what plays
// only at an hour of the night, after a part whose length the game decides. Between lines "choose", "or" and "end" are ways, each starting with a sync line: the way whose
// first sync comes first plays, the others never start, and what follows "end" goes on from that way's last part (an
// enemy that comes either way round). A choose holds no other. In place of x y, "to <x> <z> [strength]" walks the
// player toward that place, the stick that far over (1 by default: a walk slow enough to leap a gap, where a run goes
// over its edge), and "chase <object id hex> [reach]" toward the nearest object of that
// id (or with a number after the reach, toward that hit sphere of it: a boss hurt only in its head; or after the reach
// "match <offset hex> <object id hex> <offset hex>", toward the one whose state byte at the first offset holds what
// the first object of the other id holds at the second: a shell game's cup that hides the ball), each until
// within reach (20 and 30 units by default): dino_story_pass works out the stick each pass
// (story.cpp's story_steer), so a script finds a place or an enemy that moves, whichever way the camera turned.
// "ride to <x> <z> [reach]" and "ride <object id hex> [reach]" do the same for a player on a vehicle that turns by
// stick x and goes by stick y (story_steer's ride), until within reach (0, never, by default). "place <x> <y> <z>"
// moves the player there once, as the line starts, with the stick centred (story.cpp's story_move_player), so from a
// place a script tries a walk or a leap over and over without the walk there. A drop's air time adds up from one place
// to the next, and enough of it puts her back at the run's --place, as a fall into the cloud does. A line "menu <n>
// <buttons hex>" presses those buttons, a fifth of a second each half second with the stick centred, in place of the
// script's lines whenever the game shows menu n (story.cpp's story_menu): "menu 9 8000" continues after a game over,
// wherever in the script it comes, as a player does. The parts' clocks go on meanwhile.
struct ScriptedInput {
    double at;
    uint32_t buttons;
    float x, y;
    float camera_x, camera_y;
    int part;
    bool steer, ride;
    int oid, sphere;
    float to_x, to_z, reach;
    float strength;
    int match = -1, match_oid = 0, match_from = 0;
    bool place;
    float place_y;
};
static std::vector<ScriptedInput> input_script;
// The steering line being played (to or chase), and the stick the last pass worked out for it.
static std::atomic<const ScriptedInput*> steering = nullptr;
static std::atomic<float> steer_stick_x = 0.0f;
static std::atomic<float> steer_stick_y = 0.0f;
// The place line last started, which the next pass moves the player to, and the one it last moved her for.
static std::atomic<const ScriptedInput*> placing = nullptr;
static const ScriptedInput* placed = nullptr;
// Each sync line's bit (or object for a near), and the --input time it started (-1 until then). Part 0, before any,
// starts at 0. A part waits for one of its after parts to have started (the part before it, or each way's last part
// after a choose's end); the first parts of a choose's ways share a choice, of which one only starts.
enum class SyncKind { First, Next, Near, Act, State, Hour };
static constexpr int max_input_ways = 4;
struct InputPart {
    SyncKind kind;
    int bit;
    float x, z, reach;
    int act;
    int offset, mask, value;
    int after[max_input_ways];
    int afters;
    int choice;
};
static constexpr int max_input_parts = 96;
static InputPart input_part[max_input_parts];
static std::atomic<double> input_part_start[max_input_parts];
static int input_parts = 1;
// The menu line's menu (-1 with none) and buttons, and the menu the game showed at its last pass.
static int input_menu = -1;
static uint32_t input_menu_buttons = 0;
static std::atomic<int> shown_menu = -1;

static double script_seconds();

// Whether part i may start now: it hasn't, no other way of its choice has, and one of its after parts has.
static bool input_part_waits(int i) {
    const InputPart& part = input_part[i];
    if (input_part_start[i] >= 0.0) {
        return false;
    }
    for (int j = 1; part.choice != 0 && j < input_parts; j++) {
        if (input_part[j].choice == part.choice && input_part_start[j] >= 0.0) {
            return false;
        }
    }
    for (int k = 0; k < part.afters; k++) {
        if (input_part_start[part.after[k]] >= 0.0) {
            return true;
        }
    }
    return false;
}

// A sync hour line's window: from one hour to the other, over midnight where the first is the later.
static bool in_hours(float hours, float from, float to) {
    if (hours < 0.0f) {
        return false;
    }
    return from <= to ? hours >= from && hours < to : hours >= from || hours < to;
}

static void start_input_part(int i) {
    input_part_start[i] = script_seconds();
    fprintf(stderr, "--input: part %d (sync %s0x%X) at %.1f s\n", i,
        input_part[i].kind == SyncKind::Next ? "next " : input_part[i].kind == SyncKind::Near ? "near " :
        input_part[i].kind == SyncKind::Act ? "act " : input_part[i].kind == SyncKind::State ? "state " :
        input_part[i].kind == SyncKind::Hour ? "hour " : "",
        input_part[i].bit, input_part_start[i].load());
}

static void load_input_script(const char* path) {
    FILE* f = fopen(path, "r");
    if (f == nullptr) {
        fprintf(stderr, "--input: can't open %s\n", path);
        return;
    }
    char line[256];
    input_part_start[0] = 0.0;
    // What the next sync line's part waits for, and an open choose: what its ways wait for, their last parts so far,
    // and whether the next sync starts a way.
    int after[max_input_ways] = { 0 };
    int afters = 1;
    int choose_after[max_input_ways];
    int choose_afters = 0;
    int way_ends[max_input_ways];
    int ways = 0;
    int choice = 0;
    bool way_starts = false;
    while (fgets(line, sizeof(line), f) != nullptr) {
        ScriptedInput in{};
        InputPart part{};
        if (strncmp(line, "choose", 6) == 0) {
            memcpy(choose_after, after, sizeof(after));
            choose_afters = afters;
            ways = 0;
            choice++;
            way_starts = true;
        }
        else if ((strncmp(line, "or", 2) == 0 && (line[2] == '\n' || line[2] == '\r' || line[2] == '\0')) ||
            strncmp(line, "end", 3) == 0) {
            if (choose_afters != 0 && !way_starts && ways < max_input_ways) {
                way_ends[ways++] = input_parts - 1;
            }
            if (line[0] == 'o') {
                memcpy(after, choose_after, sizeof(after));
                afters = choose_afters;
                way_starts = true;
            }
            else {
                memcpy(after, way_ends, sizeof(way_ends));
                afters = ways;
                choose_afters = 0;
                way_starts = false;
            }
        }
        else if (input_parts < max_input_parts && (sscanf(line, "sync next %x", &part.bit) == 1 ? (part.kind = SyncKind::Next, true) :
            sscanf(line, "sync near %x %f %f %f", &part.bit, &part.x, &part.z, &part.reach) == 4 ? (part.kind = SyncKind::Near, true) :
            sscanf(line, "sync act %x %d", &part.bit, &part.act) == 2 ? (part.kind = SyncKind::Act, true) :
            sscanf(line, "sync hour %f %f", &part.x, &part.z) == 2 ? (part.bit = 0, part.kind = SyncKind::Hour, true) :
            sscanf(line, "sync state %x %f %f %f %x %x %x", &part.bit, &part.x, &part.z, &part.reach, &part.offset, &part.mask,
                &part.value) == 7 ? (part.kind = SyncKind::State, true) :
            sscanf(line, "sync %x", &part.bit) == 1)) {
            memcpy(part.after, after, sizeof(after));
            part.afters = afters;
            part.choice = way_starts ? choice : 0;
            way_starts = false;
            input_part[input_parts] = part;
            input_part_start[input_parts] = -1.0;
            after[0] = input_parts;
            afters = 1;
            input_parts++;
        }
        else if (sscanf(line, "menu %d %x", &input_menu, &input_menu_buttons) == 2) {
        }
        else if (line[0] != '#' && sscanf(line, "%lf %x to %f %f", &in.at, &in.buttons, &in.to_x, &in.to_z) == 4) {
            in.steer = true;
            if (sscanf(line, "%*f %*x to %*f %*f %f", &in.strength) != 1) {
                in.strength = 1.0f;
            }
            in.oid = -1;
            in.reach = 20.0f;
            in.part = input_parts - 1;
            input_script.push_back(in);
        }
        else if (line[0] != '#' && sscanf(line, "%lf %x chase %x %f %d", &in.at, &in.buttons, &in.oid, &in.reach, &in.sphere) >= 3) {
            in.steer = true;
            if (sscanf(line, "%*f %*x chase %*x %*f %d", &in.sphere) != 1) {
                in.sphere = -1;
            }
            if (sscanf(line, "%*f %*x chase %*x %*f match %x %x %x", &in.match, &in.match_oid, &in.match_from) != 3) {
                in.match = -1;
            }
            in.strength = 1.0f;
            if (in.reach <= 0.0f) {
                in.reach = 30.0f;
            }
            in.part = input_parts - 1;
            input_script.push_back(in);
        }
        else if (line[0] != '#' && sscanf(line, "%lf %x place %f %f %f", &in.at, &in.buttons, &in.to_x, &in.place_y, &in.to_z) == 5) {
            in.place = true;
            in.part = input_parts - 1;
            input_script.push_back(in);
        }
        else if (line[0] != '#' && sscanf(line, "%lf %x ride to %f %f %f", &in.at, &in.buttons, &in.to_x, &in.to_z, &in.reach) >= 4) {
            in.strength = 1.0f;
            in.steer = true;
            in.ride = true;
            in.oid = -1;
            in.sphere = -1;
            in.part = input_parts - 1;
            input_script.push_back(in);
        }
        else if (line[0] != '#' && sscanf(line, "%lf %x ride %x %f", &in.at, &in.buttons, &in.oid, &in.reach) >= 3) {
            in.strength = 1.0f;
            in.steer = true;
            in.ride = true;
            in.sphere = -1;
            in.part = input_parts - 1;
            input_script.push_back(in);
        }
        else if (line[0] != '#' && sscanf(line, "%lf %x %f %f %f %f", &in.at, &in.buttons, &in.x, &in.y, &in.camera_x, &in.camera_y) >= 2) {
            in.part = input_parts - 1;
            input_script.push_back(in);
        }
    }
    fclose(f);
}

// Seconds since the game's first input read, the clock --input and --warp count by.
static std::atomic<bool> script_clock_started = false;
static std::chrono::steady_clock::time_point script_clock_start;

static double script_seconds() {
    if (!script_clock_started) {
        return -1.0;
    }
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - script_clock_start).count();
}

extern "C" double dino_script_seconds() {
    return script_seconds();
}

// story.cpp's hook on func_80014670, as the game sets a bit: a sync line waiting for it starts its part now, a sync
// next only once the part before it has started, at an earlier set.
extern "C" void dino_input_bit_set(int bit, int value) {
    // Last part first, so a sync next after a part this same set starts waits for the set after it.
    for (int i = input_parts - 1; i >= 1; i--) {
        const InputPart& part = input_part[i];
        if (value == 0 || part.bit != bit || part.kind == SyncKind::Near || part.kind == SyncKind::Act ||
            part.kind == SyncKind::State || part.kind == SyncKind::Hour) {
            continue;
        }
        if (part.kind == SyncKind::Next ? !input_part_waits(i) : input_part_start[i] >= 0.0) {
            continue;
        }
        start_input_part(i);
    }
}

// --warp <index>@<seconds>[,<index>@<seconds>...] (development): at each time on the --input clock, warp the player to
// that entry of the game's warp table (ROM file 30, 16 bytes an entry: the position and its layer), as the game's own
// warps do. The game's main loop asks once a pass (us.toml's hook on func_800145AC), so the warp runs on its thread.
struct ScriptedWarp {
    int index;
    double at;
};
static std::vector<ScriptedWarp> warps;
static size_t next_warp = 0;

extern "C" int dino_warp_due() {
    if (next_warp >= warps.size() || script_seconds() < warps[next_warp].at) {
        return -1;
    }
    int index = warps[next_warp++].index;
    fprintf(stderr, "--warp: warping to %d at %.1f s\n", index, script_seconds());
    return index;
}

// --story <point>[@<seconds>][,<warp>] (development, src/game/story.cpp): at that time on the --input clock, 2 s by
// default, start a run from that point of the story, at that entry of the warp table if one is given. --place
// <x>,<y>,<z>[,<layer>[,<facing>]] starts it there instead, and --bits <hex>[=<value>],... sets more of the game's bits
// at that start. From the start on, or from the first pass with --report, a line a second says where the player is
// (every DINO_REPORT_EVERY seconds with it set, for a quick move such as a jump). The same
// hook as --warp's, so this runs on the game's main thread too. --watch-bits <hex>,...|all prints a line each time the
// game sets one of those bits, or with all each time a bit changes (story.cpp). With DINO_CHECK_HEAP set, each pass
// checks the game's heaps for a block written past its end (heap.cpp). --sidekick kyte|tricky brings one out at the
// player whenever none is (story.cpp).
static bool story_due = false;
static double story_at = 2.0;
static double story_reported = -1.0;
static const double story_report_every = std::getenv("DINO_REPORT_EVERY") ? std::atof(std::getenv("DINO_REPORT_EVERY")) : 1.0;

// The development options a run can also be given after it starts (--warp, --story, --place, --report, --bits,
// --watch-bits, --time, --sidekick): true with the one at argv[i] taken, i moved past its value.
static bool dev_option(int argc, char** argv, int& i) {
    if (strcmp(argv[i], "--warp") == 0 && i + 1 < argc) {
        for (const char* p = argv[++i]; p != nullptr; p = strchr(p, ',') ? strchr(p, ',') + 1 : nullptr) {
            ScriptedWarp w{};
            if (sscanf(p, "%d@%lf", &w.index, &w.at) == 2) {
                warps.push_back(w);
            }
        }
    }
    else if (strcmp(argv[i], "--story") == 0 && i + 1 < argc) {
        char name[64] = {};
        const char* arg = argv[++i];
        sscanf(arg, "%63[^@,]", name);
        story_due = dino::story_choose(name);
        if (const char* at = strchr(arg, '@')) {
            story_at = atof(at + 1);
        }
        if (const char* comma = strchr(arg, ',')) {
            dino::story_set_warp(atoi(comma + 1));
        }
    }
    else if (strcmp(argv[i], "--place") == 0 && i + 1 < argc) {
        dino::story_set_place(argv[++i]);
    }
    else if (strcmp(argv[i], "--report") == 0) {
        story_reported = 0.0;
    }
    else if (strcmp(argv[i], "--bits") == 0 && i + 1 < argc) {
        dino::story_add_bits(argv[++i]);
    }
    else if (strcmp(argv[i], "--watch-bits") == 0 && i + 1 < argc) {
        dino::story_watch_bits(argv[++i]);
    }
    else if (strcmp(argv[i], "--time") == 0 && i + 1 < argc) {
        dino::story_set_time(argv[++i]);
    }
    else if (strcmp(argv[i], "--sidekick") == 0 && i + 1 < argc) {
        dino::story_set_sidekick(argv[++i]);
    }
    else {
        return false;
    }
    return true;
}

#ifdef __EMSCRIPTEN__
// A page has no command line, so its plans (N64Recomp-browser's tools/play_page.mjs, docs/web.md) give the same
// options as one line from the page's thread: they write it, ended by a 0, into the buffer _dino_web_options_line()
// gives, then call _dino_web_options() (tools/survey.js's options()). The game's main thread takes the line at its
// next pass (dino_story_pass, below), so the times in it are on the --input clock as it is by then: a --warp's @0 and
// a --story's default 2 s are at once. Each line is a start of its own: the --bits and --place of the line before are
// forgotten. Until it is taken there is no buffer for another (null).
static char web_line[1024];
static std::atomic<bool> web_line_ready = false;

extern "C" EMSCRIPTEN_KEEPALIVE char* dino_web_options_line() {
    return web_line_ready ? nullptr : web_line;
}

extern "C" EMSCRIPTEN_KEEPALIVE void dino_web_options() {
    web_line[sizeof(web_line) - 1] = 0;
    web_line_ready = true;
}

static void take_web_options() {
    if (!web_line_ready) {
        return;
    }
    fprintf(stderr, "dino_web_options: %s\n", web_line);
    dino::story_forget();
    std::vector<char*> args{ nullptr };
    for (char* word = strtok(web_line, " "); word != nullptr; word = strtok(nullptr, " ")) {
        args.push_back(word);
    }
    for (int i = 1; i < (int)args.size(); i++) {
        if (!dev_option((int)args.size(), args.data(), i)) {
            fprintf(stderr, "dino_web_options: no option %s\n", args[i]);
        }
    }
    web_line_ready = false;
}
#endif

void watch_writes_arm(uint8_t* rdram);

extern "C" void dino_story_pass(uint8_t* rdram, recomp_context* ctx) {
    watch_writes_arm(rdram);
#ifdef __EMSCRIPTEN__
    take_web_options();
#endif
    double now = script_seconds();
    if (input_menu >= 0) {
        shown_menu = dino::story_menu(rdram);
    }
    if (const ScriptedInput* in = placing.exchange(nullptr)) {
        dino::story_move_player(rdram, ctx, in->to_x, in->place_y, in->to_z);
    }
    if (const ScriptedInput* in = steering) {
        float x, y;
        dino::story_steer(rdram, ctx, in->oid, in->sphere, in->to_x, in->to_z, in->reach, in->ride, &x, &y, in->match, in->match_oid,
            in->match_from);
        steer_stick_x = x * in->strength;
        steer_stick_y = y * in->strength;
    }
    for (int i = 1; i < input_parts; i++) {
        const InputPart& part = input_part[i];
        if (input_part_waits(i) &&
            (part.kind == SyncKind::Near ? dino::story_object_near(rdram, ctx, part.bit, part.x, part.z, part.reach) :
             part.kind == SyncKind::Act ? dino::story_object_act(rdram, part.bit, part.act) :
             part.kind == SyncKind::Hour ? in_hours(dino::story_hours(rdram, ctx), part.x, part.z) :
             part.kind == SyncKind::State && dino::story_object_state(rdram, part.bit, part.x, part.z, part.reach,
                 part.offset, part.mask, part.value))) {
            start_input_part(i);
        }
    }
    dino::story_timed_bits(rdram, ctx, now);
    dino::story_timed_time(rdram, ctx, now);
    dino::story_timed_sidekick(rdram, ctx, now);
    static const bool check_heap = getenv("DINO_CHECK_HEAP") != nullptr;
    if (check_heap) {
        dino::heap_check(rdram, now);
    }
    if (story_due && now >= story_at) {
        story_due = false;
        story_reported = now;
        dino::story_start(rdram, ctx);
    }
    else if (story_reported >= 0.0 && now >= story_reported + story_report_every) {
        story_reported = now;
        dino::story_report(rdram, ctx, now);
    }
}

static bool get_n64_input(int player_index, uint16_t* buttons_out, float* x_out, float* y_out) {
    bool ret = recompinput::profiles::get_n64_input(player_index, buttons_out, x_out, y_out);
    if (player_index == 0) {
        dino::add_mouse_buttons(buttons_out);
    }
    if (!script_clock_started.exchange(true)) {
        script_clock_start = std::chrono::steady_clock::now();
    }
    if (!input_script.empty() && player_index == 0) {
        double now = script_seconds();
        const ScriptedInput* steer_line = nullptr;
        for (const ScriptedInput& in : input_script) {
            double start = input_part_start[in.part];
            if (start >= 0.0 && start + in.at <= now) {
                *buttons_out = (uint16_t)in.buttons;
                *x_out = in.steer ? steer_stick_x.load() : in.x;
                *y_out = in.steer ? steer_stick_y.load() : in.y;
                steer_line = &in;
                dino::set_scripted_camera(in.camera_x, in.camera_y);
                ret = true;
            }
        }
        steering = steer_line != nullptr && steer_line->steer ? steer_line : nullptr;
        if (steer_line != nullptr && steer_line->place && steer_line != placed) {
            placed = steer_line;
            placing = steer_line;
        }
        if (input_menu >= 0 && shown_menu == input_menu) {
            *buttons_out = fmod(now, 0.5) < 0.2 ? (uint16_t)input_menu_buttons : 0;
            *x_out = 0.0f;
            *y_out = 0.0f;
            ret = true;
        }
    }
    return ret;
}

// --boot (development): start the game on the launcher's first frame, as its Start Game option does, so a run
// needs nobody at the window. Needs the ROM already stored. --boot-after <seconds> starts it that long after the
// launcher's first frame instead, as a player who leaves the launcher open first.
static bool autoboot = false;
static double autoboot_after = 0.0;

void on_launcher_update(recompui::LauncherMenu*) {
    static bool done = false;
    if (!autoboot || done) {
        return;
    }
    static const auto first_frame = std::chrono::steady_clock::now();
    if (std::chrono::duration<double>(std::chrono::steady_clock::now() - first_frame).count() < autoboot_after) {
        return;
    }
    done = true;
    std::u8string game_id = supported_games[0].game_id;
    if (!recomp::is_rom_valid(game_id)) {
        fprintf(stderr, "--boot: no valid stored ROM, staying in the launcher\n");
        return;
    }
    recomp::start_game(game_id, "");
    recompui::hide_all_contexts();
}

void on_launcher_init(recompui::LauncherMenu* menu) {
    const recomp::GameEntry& game = supported_games[0];
    auto game_options_menu = menu->init_game_options_menu(game.game_id, game.mod_game_id, game.display_name, game.thumbnail_bytes);
    game_options_menu->add_default_options();
}

void enable_texture_pack(recomp::mods::ModContext& context, const recomp::mods::ModHandle& mod) {
    recompui::renderer::enable_texture_pack(context, mod);
}

void disable_texture_pack(recomp::mods::ModContext&, const recomp::mods::ModHandle& mod) {
    recompui::renderer::disable_texture_pack(mod);
}

void reorder_texture_pack(recomp::mods::ModContext&) {
    recompui::renderer::trigger_texture_pack_update();
}

void install_crash_trace();
void print_stacks_after(double seconds);
void watch_writes(const char* spec);

int main(int argc, char** argv) {
    install_crash_trace();
    for (int i = 1; i < argc; i++) {
        if (dev_option(argc, argv, i)) {
            continue;
        }
        if (strcmp(argv[i], "--boot") == 0) {
            autoboot = true;
        }
        else if (strcmp(argv[i], "--boot-after") == 0 && i + 1 < argc) {
            autoboot = true;
            autoboot_after = atof(argv[++i]);
        }
        else if (strcmp(argv[i], "--input") == 0 && i + 1 < argc) {
            load_input_script(argv[++i]);
        }
        else if (strcmp(argv[i], "--window") == 0 && i + 1 < argc) {
            sscanf(argv[++i], "%dx%d", &window_width, &window_height);
        }
        else if (strcmp(argv[i], "--stacks") == 0 && i + 1 < argc) {
            print_stacks_after(atof(argv[++i]));
        }
        else if (strcmp(argv[i], "--watch") == 0 && i + 1 < argc) {
            watch_writes(argv[++i]);
        }
    }

    recomp::Version project_version{};
    if (!recomp::Version::from_string(version_string, project_version)) {
        ultramodern::error_handling::message_box(("Invalid version string: " + version_string).c_str());
        return EXIT_FAILURE;
    }

#if (defined(__linux__) || defined(_WIN32)) && !defined(__EMSCRIPTEN__)
    // RecompFrontend finds assets/ (and portable.txt) in the working directory, which a desktop launcher, a shortcut
    // or a shell elsewhere doesn't set to the release's folder: when assets/ isn't there, work from the program's own
    // folder. Without assets/ the launcher throws on its first frame and the program closes. A dev build run from the
    // repo's root keeps the root, which is where assets/ is.
    {
        std::error_code ec;
        if (!std::filesystem::is_directory("assets", ec)) {
#ifdef _WIN32
            wchar_t exe_path[MAX_PATH];
            DWORD exe_len = GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
            std::filesystem::path exe_dir = std::filesystem::path(std::wstring(exe_path, exe_len)).parent_path();
            // is_directory left its "not found" in ec.
            ec = exe_len == 0 || exe_len == MAX_PATH ? std::make_error_code(std::errc::filename_too_long) : std::error_code{};
#else
            std::filesystem::path exe_dir = std::filesystem::read_symlink("/proc/self/exe", ec).parent_path();
#endif
            if (!ec && std::filesystem::is_directory(exe_dir / "assets", ec)) {
                std::filesystem::current_path(exe_dir, ec);
            }
        }
    }
#endif

#ifdef _WIN32
    timeBeginPeriod(1);
    SetConsoleOutputCP(CP_UTF8);
    // wasapi; directsound has had sample queueing issues. One already set wins, so a test can record the game's sound
    // with SDL's disk driver (SDL_AUDIODRIVER=disk, SDL_DISKAUDIOFILE) instead of playing it.
    SDL_setenv("SDL_AUDIODRIVER", "wasapi", false);
#endif

#ifndef __EMSCRIPTEN__
    NFD_Init();
#endif

    recompui::programconfig::set_program_name(std::string{ dino::program_name });
    recompui::programconfig::set_program_id(std::u8string{ dino::program_id });

    // From here a crash in a Windows build writes a report and a minidump into the config folder and names them in a
    // box (crash_report.cpp).
    crash_report::install(recompui::file::get_app_folder_path(),
        std::string{ dino::program_name } + " v" + version_string);

    SDL_InitSubSystem(SDL_INIT_AUDIO);
    reset_audio(48000);

    std::u8string controller_db_path = (recompui::file::get_program_path() / "recompcontrollerdb.txt").u8string();
    if (SDL_GameControllerAddMappingsFromFile(reinterpret_cast<const char*>(controller_db_path.c_str())) < 0) {
        fprintf(stderr, "Failed to load controller mappings: %s\n", SDL_GetError());
    }

    recompui::register_primary_font("ChiaroNormal.otf", "Chiaro");
    recompui::register_extra_font("ChiaroBold.otf");

    recomp::register_config_path(recompui::file::get_app_folder_path());

    for (const auto& game : supported_games) {
        recomp::register_game(game);
    }

    recompui::register_ui_exports();

    dino::register_overlays();
    dino::register_patches();
    dino::register_mod_exports();

    // One player, on any pad or the keyboard.
    recompinput::players::set_single_player_mode(true);

    dino::init_camera();
    dino::init_config();

    recompui::register_launcher_init_callback(on_launcher_init);
    recompui::register_launcher_update_callback(on_launcher_update);

    recomp::rsp::callbacks_t rsp_callbacks{
        .get_rsp_microcode = get_rsp_microcode,
    };

    // Skip Buffering: RT64 presents a framebuffer once the game swaps to it at a VI. Present Early, which shows one as
    // soon as a task fills it, is untried with this game.
    // Render to RAM stays RT64's default, the exact copy of each list's frame into RDRAM, on the desktop and the page,
    // though on the page each list waits 5-6 ms for it: the game's CPU reads its frames. Pausing copies the frame on
    // screen (D_800BCCA8) to the pause menu's backdrop (D_800BCE08, func_8005DA10's _bcopy), which a frame a list old
    // would do; but a cutscene's ghosting (transition 10: CloudRunner Fortress's sequence 65, SwapStone Circle's 424
    // and 427, and others) has func_8005324C average the frame its list just drew (D_800BCCAC) into the one on screen
    // every frame, once func_80037924 has seen the list done, and that blend is the frame swapped in next: it needs the
    // newest frame in RAM at the list's end, and a copy landing a list late would write over the blend. Its CPU writes
    // a frame otherwise only on the crash screen (func_800630D4, func_80062D38).
    ultramodern::renderer::callbacks_t renderer_callbacks{
        .create_render_context = [](uint8_t* rdram, ultramodern::renderer::WindowHandle window_handle, bool developer_mode) {
            return recompui::renderer::create_render_context(rdram, window_handle, ultramodern::renderer::PresentationMode::SkipBuffering, developer_mode);
        },
    };

    ultramodern::gfx_callbacks_t gfx_callbacks{
        .create_gfx = create_gfx,
        .create_window = create_window,
        .update_gfx = update_gfx,
    };

    ultramodern::audio_callbacks_t audio_callbacks{
        .queue_samples = queue_samples,
        .get_frames_remaining = get_frames_remaining,
        .set_frequency = set_frequency,
    };

    ultramodern::input::callbacks_t input_callbacks{
        .poll_input = recompinput::poll_inputs,
        .get_input = get_n64_input,
        .set_rumble = recompinput::set_rumble,
        .get_connected_device_info = get_connected_device_info,
    };

    ultramodern::events::callbacks_t thread_callbacks{
        .vi_callback = recompinput::update_rumble,
        .gfx_init_callback = nullptr,
    };

    ultramodern::error_handling::callbacks_t error_handling_callbacks{
        .message_box = recompui::message_box,
    };

    // Texture packs: an .rtz holding an rt64.json.
    recomp::mods::ModContentType texture_pack_content_type{
        .content_filename = "rt64.json",
        .allow_runtime_toggle = true,
        .on_enabled = enable_texture_pack,
        .on_disabled = disable_texture_pack,
        .on_reordered = reorder_texture_pack,
    };
    auto texture_pack_content_type_id = recomp::mods::register_mod_content_type(texture_pack_content_type);
    recomp::mods::register_mod_container_type("rtz", std::vector{ texture_pack_content_type_id }, false);

    // Value-initialized: the runtime calls create_window only while cfg.window_handle is empty.
    recomp::Configuration cfg{};
    cfg.project_version = project_version;
    cfg.rsp_callbacks = rsp_callbacks;
    cfg.renderer_callbacks = renderer_callbacks;
    cfg.audio_callbacks = audio_callbacks;
    cfg.input_callbacks = input_callbacks;
    cfg.gfx_callbacks = gfx_callbacks;
    cfg.events_callbacks = thread_callbacks;
    cfg.error_handling_callbacks = error_handling_callbacks;
    cfg.threads_callbacks = { .get_game_thread_name = game_thread_name };
    recomp::start(cfg);

#ifndef __EMSCRIPTEN__
    NFD_Quit();
#endif

#ifdef _WIN32
    timeEndPeriod(1);
#endif

    return EXIT_SUCCESS;
}
