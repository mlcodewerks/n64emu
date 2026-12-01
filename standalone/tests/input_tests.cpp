#include "imgui.h"
#include "input.h"
#include "input_window.h"
#include <cmath>
#include <cstdio>
#include <fstream>
static void require(bool ok, const char *message) {
    if (!ok)
        throw std::runtime_error(message);
}
static InputOutput button(unsigned id) { return {RETRO_DEVICE_JOYPAD, 0, id}; }
static InputOutput axis(unsigned stick, unsigned id) { return {RETRO_DEVICE_ANALOG, stick, id}; }
static std::vector<std::array<unsigned, 3>> key_events;
static void RETRO_CALLCONV key_event(bool down, unsigned key, uint32_t character, uint16_t) {
    key_events.push_back({unsigned(down), key, character});
}
static InputSnapshot neutral() {
    InputSnapshot snapshot;
    for (unsigned i = 0; i < 2; ++i) {
        InputController c;
        c.id = "xinput:" + std::to_string(i);
        c.name = "Xbox controller " + std::to_string(i + 1);
        c.xinput = true;
        snapshot.controllers.push_back(c);
    }
    InputController c;
    c.id = "dinput:test-guid";
    c.name = "Test flight stick";
    snapshot.controllers.push_back(c);
    return snapshot;
}
int main(int argc, char **argv) {
    if (argc != 2)
        return 2;
    try {
        auto root = fs::absolute(fs::u8path(argv[1]));
        fs::create_directories(root);
        {
            Input input;
            for (const auto &player : input.profile.players) {
                require(player.bindings.size() == 16, "Cleared defaults lost configurable controls");
                for (const auto &binding : player.bindings) {
                    require(binding.positive.empty() && binding.negative.empty(),
                            "A new player has preassigned input bindings");
                    require(n64_input_output(binding.output), "Non-N64 control exposed in defaults");
                }
            }
            auto snapshot = neutral();
            snapshot.keys.fill(true);
            snapshot.mouse_buttons = 31;
            for (auto &controller : snapshot.controllers) {
                controller.buttons.fill(true);
                controller.axes.fill(32767);
                controller.hats.fill(4500);
            }
            input.apply_snapshot(snapshot);
            for (unsigned player = 0; player < input_players; ++player) {
                require(input.state(player, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_MASK) == 0,
                        "Unbound controls emitted buttons");
                for (unsigned stick = 0; stick < 2; ++stick)
                    for (unsigned axis_id = 0; axis_id < 2; ++axis_id)
                        require(input.state(player, RETRO_DEVICE_ANALOG, stick, axis_id) == 0,
                                "Unbound controls moved an analog stick");
            }
            require(input_output_name(button(0)) == "A Button" &&
                        input_output_name(button(8)) == "C-Down" &&
                        input_output_name(axis(0, 1)) == "Control Stick Y",
                    "Standalone binding labels must use N64 controls");
            input.binding(0, button(14)).positive = {{InputKind::Key, "keyboard", 'T', 0}};
            input.binding(0, axis(1, 0)).positive = {{InputKind::Key, "keyboard", 'Y', 0}};
            const auto visible = input.visible_bindings(0);
            require(visible.size() == 16 && std::all_of(visible.begin(), visible.end(), n64_input_output),
                    "Old generic bindings exposed stick clicks or a second stick");
            input.binding(0, button(0)).positive = {{InputKind::Key, "keyboard", 'K', 0}};
            input.reset_player(0);
            require(input.binding(0, button(0)).positive.empty(), "Reset restored preassigned controls");
        }
        {
            Input input;
            auto snapshot = neutral();
            for (unsigned player : {0u, 1u}) {
                input.binding(player, button(0)).positive = {{InputKind::Button, "@xinput", 0, 0}};
                input.binding(player, button(8)).positive = {{InputKind::Button, "@xinput", 8, 0}};
            }
            input.binding(0, button(10)).positive = {{InputKind::Button, "@dinput", 4, 0}};
            input.binding(0, axis(0, 0)).positive = {{InputKind::Axis, "@xinput", 0, 0},
                                                   {InputKind::Axis, "@dinput", 0, 0}};
            input.assign("xinput:1", 0, true);
            input.assign("dinput:test-guid", 0, true);
            snapshot.controllers[0].buttons[0] = true;
            snapshot.controllers[1].buttons[8] = true;
            snapshot.controllers[2].buttons[4] = true;
            input.apply_snapshot(snapshot);
            require(input.state(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B) == 1 &&
                        input.state(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_A) == 1 &&
                        input.state(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L) == 1,
                    "Three controllers did not combine on one player");
            require(input.state(1, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_A) == 1,
                    "One physical device could not feed two players");
            snapshot.controllers[1].buttons[0] = true;
            snapshot.controllers[0].buttons[0] = false;
            input.apply_snapshot(snapshot);
            require(input.state(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B) == 1,
                    "Releasing one controller released another controller's held button");
            snapshot.controllers[0].axes[0] = -24000;
            snapshot.controllers[1].axes[0] = 30000;
            input.apply_snapshot(snapshot);
            require(input.state(0, RETRO_DEVICE_ANALOG, 0, 0) == 30000,
                    "Strongest analog movement did not win");
            auto &b = input.binding(0, axis(0, 0));
            b.sensitivity = 200;
            b.invert = true;
            input.apply_snapshot(snapshot);
            require(input.state(0, RETRO_DEVICE_ANALOG, 0, 0) == -32768,
                    "Analog sensitivity/inversion did not clamp");
            input.assign("xinput:1", 0, false);
            snapshot.controllers[0].axes[0] = 1000;
            snapshot.controllers[2].axes[0] = 0;
            input.apply_snapshot(snapshot);
            require(input.state(0, RETRO_DEVICE_ANALOG, 0, 0) == 0, "Stick deadzone failed");
            snapshot.controllers.clear();
            input.apply_snapshot(snapshot);
            require(input.state(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_MASK) == 0,
                    "Disconnect retained controller buttons");
        }
        {
            Input input;
            auto snapshot = neutral();
            auto &b = input.binding(0, axis(0, 0));
            b.mode = AnalogMode::Digital;
            b.strength = 50;
            b.positive = {{InputKind::Key, "keyboard", 'D', 0}};
            b.negative = {{InputKind::Key, "keyboard", 'A', 0}};
            snapshot.keys['D'] = true;
            input.apply_snapshot(snapshot);
            require(std::abs(input.state(0, RETRO_DEVICE_ANALOG, 0, 0) - 16384) <= 1,
                    "Keyboard-to-stick strength failed");
            snapshot.keys['A'] = true;
            input.apply_snapshot(snapshot);
            require(input.state(0, RETRO_DEVICE_ANALOG, 0, 0) == 0,
                    "Opposite digital stick directions did not cancel");
            b.mode = AnalogMode::Mapped;
            b.positive = {{InputKind::Button, "xinput:0", 0, 0}};
            snapshot.controllers[0].buttons[0] = true;
            input.apply_snapshot(snapshot);
            require(input.state(0, RETRO_DEVICE_ANALOG, 0, 0) == 32767,
                    "Controller button could not drive analog stick");
            b.mode = AnalogMode::Mouse;
            b.mouse_sensitivity = 500;
            snapshot.mouse_x = 3;
            input.apply_snapshot(snapshot);
            require(input.state(0, RETRO_DEVICE_ANALOG, 0, 0) == 1500, "Mouse-to-stick sensitivity failed");
            snapshot.mouse_x = 0;
            input.apply_snapshot(snapshot);
            require(input.state(0, RETRO_DEVICE_ANALOG, 0, 0) == 0, "Mouse stick did not return to center");
            const InputOutput gun_x{RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_SCREEN_X};
            const InputOutput gun_y{RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_SCREEN_Y};
            input.binding(0, gun_x).mode = AnalogMode::Mouse;
            input.binding(0, gun_y).mode = AnalogMode::Mouse;
            input.binding(0, gun_x).mouse_sensitivity = 500;
            input.binding(0, gun_y).mouse_sensitivity = 500;
            snapshot.mouse_x = 3;
            snapshot.mouse_y = -2;
            input.apply_snapshot(snapshot);
            require(input.state(0, gun_x.device, 0, gun_x.id) == 1500 &&
                        input.state(0, gun_y.device, 0, gun_y.id) == -1000,
                    "Mouse axis mappings confused lightgun X and Y");
            snapshot.mouse_x = snapshot.mouse_y = 0;
            input.binding(0, button(3)).positive = {{InputKind::Axis, "xinput:0", 0, -1}};
            snapshot.controllers[0].axes[0] = -20000;
            input.apply_snapshot(snapshot);
            require(input.state(0, RETRO_DEVICE_JOYPAD, 0, 3) == 1,
                    "Negative stick direction could not drive digital button");
            snapshot.controllers[0].axes[0] = 20000;
            input.apply_snapshot(snapshot);
            require(input.state(0, RETRO_DEVICE_JOYPAD, 0, 3) == 0,
                    "Stick digital direction ignored its sign");
            input.binding(0, button(10)).positive = {{InputKind::MouseButton, "mouse", 2, 0}};
            snapshot.mouse_buttons = 4;
            input.apply_snapshot(snapshot);
            require(input.state(0, RETRO_DEVICE_JOYPAD, 0, 10) == 1, "Mouse button mapping failed");
            input.apply_snapshot(snapshot, true, true);
            require(input.state(0, RETRO_DEVICE_JOYPAD, 0, 10) == 0 &&
                        input.state(0, RETRO_DEVICE_ANALOG, 0, 0) == 0,
                    "ImGui capture leaked keyboard/mouse into the game");
        }
        {
            Input input;
            auto snapshot = neutral();
            input.apply_snapshot(snapshot);
            input.begin_capture(0, button(0));
            snapshot.keys['Q'] = true;
            input.apply_snapshot(snapshot, true, true);
            require(!input.capturing() && input.binding(0, button(0)).positive[0].code == 'Q',
                    "Human-readable key capture failed");
            require(input.state(0, RETRO_DEVICE_JOYPAD, 0, 0) == 0, "Captured key leaked into emulation");
            input.apply_snapshot(snapshot);
            require(input.state(0, RETRO_DEVICE_JOYPAD, 0, 0) == 0,
                    "Captured key was not suppressed until release");
            snapshot.keys['Q'] = false;
            input.apply_snapshot(snapshot);
            snapshot.keys['Q'] = true;
            input.apply_snapshot(snapshot);
            require(input.state(0, RETRO_DEVICE_JOYPAD, 0, 0) == 1,
                    "Captured key did not work after release");
            snapshot.keys['Q'] = false;
            input.apply_snapshot(snapshot);
            input.begin_capture(0, button(0), false, true);
            snapshot.controllers[1].buttons[8] = true;
            input.apply_snapshot(snapshot);
            require(input.binding(0, button(0)).positive.size() == 2 && input.assigned("xinput:1", 0),
                    "Alternate binding capture did not retain keyboard/assign controller");
            snapshot.controllers[1].buttons[8] = false;
            input.apply_snapshot(snapshot);
            input.begin_capture(0, button(0));
            snapshot.keys[VK_ESCAPE] = true;
            input.apply_snapshot(snapshot);
            require(!input.capturing() && input.binding(0, button(0)).positive.size() == 2,
                    "Escape did not cancel capture transactionally");
            snapshot.keys[VK_ESCAPE] = false;
            snapshot.controllers[0].axes[1] = 22000;
            input.apply_snapshot(snapshot);
            input.begin_capture(0, axis(0, 1));
            input.apply_snapshot(snapshot);
            require(input.capturing(), "Held axis was captured without a fresh movement");
            snapshot.controllers[0].axes[1] = 0;
            input.apply_snapshot(snapshot);
            snapshot.controllers[0].axes[1] = -23000;
            input.apply_snapshot(snapshot);
            require(!input.capturing() && input.binding(0, axis(0, 1)).positive[0].kind == InputKind::Axis &&
                        input.binding(0, axis(0, 1)).positive[0].direction == 0,
                    "Full analog-axis capture failed");
        }
        {
            Input input;
            auto snapshot = neutral();
            input.assign("dinput:test-guid", 0, true);
            input.binding(0, button(4)).positive = {{InputKind::Hat, "@dinput", 0, 0}};
            input.binding(0, button(7)).positive = {{InputKind::Hat, "@dinput", 0, 1}};
            snapshot.controllers[2].hats[0] = 4500;
            input.apply_snapshot(snapshot);
            require(input.state(0, RETRO_DEVICE_JOYPAD, 0, 4) && input.state(0, RETRO_DEVICE_JOYPAD, 0, 7),
                    "Diagonal DirectInput POV failed");
            snapshot.pointer = {12000, -9000, true, true};
            input.apply_snapshot(snapshot);
            require(input.state(0, RETRO_DEVICE_POINTER, 0, 0) == 12000 &&
                        input.state(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_PRESSED) == 1,
                    "Pointer coordinates/press failed");
            snapshot.mouse_buttons = 1;
            input.apply_snapshot(snapshot);
            require(input.state(0, RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_TRIGGER) == 1,
                    "Mouse lightgun trigger failed");
            snapshot.pointer.inside = false;
            snapshot.touch = {{1, 2, true, true}, {3, 4, true, true}};
            input.apply_snapshot(snapshot);
            require(input.state(0, RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_IS_OFFSCREEN) &&
                        input.state(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_COUNT) == 2 &&
                        input.state(0, RETRO_DEVICE_POINTER, 1, 0) == 3,
                    "Lightgun offscreen/multitouch indexing failed");
            key_events.clear();
            input.set_keyboard_callback(key_event);
            snapshot.keys['A'] = true;
            snapshot.text = {'a'};
            input.apply_snapshot(snapshot);
            require(input.state(0, RETRO_DEVICE_KEYBOARD, 0, RETROK_a) == 1 && key_events.size() >= 2,
                    "Native keyboard state/text callbacks failed");
            snapshot.focused = false;
            input.apply_snapshot(snapshot);
            require(input.state(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_MASK) == 0 &&
                        input.state(0, RETRO_DEVICE_KEYBOARD, 0, RETROK_a) == 0,
                    "Focus loss retained input");
            require(input_key_name(VK_RSHIFT) == "Right Shift" && input_key_name('Z') == "Z" &&
                        input.binding_name({}) == "Unassigned",
                    "Input labels expose raw numeric codes");
        }
        {
            Input input;
            input.load_configuration(root);
            input.begin_core(root / L"core.dll", root / L"first.rom");
            input.select_scope(InputScope::Core);
            input.binding(2, axis(0, 0)).mode = AnalogMode::Mouse;
            input.binding(2, axis(0, 0)).mouse_sensitivity = 750;
            input.assign("mouse", 2, true);
            std::string error;
            require(input.save_configuration(error), error.c_str());
            input.select_scope(InputScope::Game);
            input.binding(2, axis(0, 0)).mouse_sensitivity = 1234;
            require(input.save_configuration(error), error.c_str());
            input.end_core();
            input.begin_core(root / L"core.dll", root / L"second.rom");
            require(input.scope() == InputScope::Core &&
                        input.binding(2, axis(0, 0)).mouse_sensitivity == 750,
                    "Game input profile leaked into another game");
            input.end_core();
            input.begin_core(root / L"core.dll", root / L"first.rom");
            require(input.scope() == InputScope::Game &&
                        input.binding(2, axis(0, 0)).mouse_sensitivity == 1234 && input.assigned("mouse", 2),
                    "Per-game profile did not restore bindings/device assignments");
            const retro_input_descriptor descriptions[] = {{0, RETRO_DEVICE_JOYPAD, 0, 0, "Cross"},
                                                           {0, RETRO_DEVICE_ANALOG, 0, 0, "Steering"},
                                                           {0, 0, 0, 0, nullptr}};
            input.set_descriptors(descriptions);
            require(input.binding(0, button(0)).label == "Cross" &&
                        input.binding(0, axis(0, 0)).label == "Steering",
                    "Core control labels were not copied");
            const retro_controller_description types[] = {
                {"Digital controller", RETRO_DEVICE_JOYPAD},
                {"Dual analog controller", RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_ANALOG, 1)}};
            const retro_controller_info ports[] = {{types, 2}, {nullptr, 0}};
            input.set_controller_info(ports);
            require(input.controller_choices(0).size() == 3 &&
                        input.controller_choices(0)[2].name == "Dual analog controller",
                    "Core controller types were not exposed");
            auto before = input.profile;
            std::ofstream(root / L"invalid.input") << "WINWEG_INPUT 2\nBIND 0 1 0 0 0 nan 0 1 100 50 0 0\n";
            require(!load_input_profile(root / L"invalid.input", input.profile, error) &&
                        input.binding(0, button(0)).positive.size() ==
                            before.players[0].bindings[0].positive.size(),
                    "Invalid profile changed active inputs");
        }
        {
            Input input;
            require(input.visible_bindings(0).size() == 16,
                    "Global defaults must remain editable without a core");
            input.begin_core(root / L"visibility-core.dll", {});
            require(input.visible_bindings(0).empty(), "Undeclared generic controls were shown for a core");
            const retro_input_descriptor descriptors[] = {
                {0, RETRO_DEVICE_JOYPAD, 0, 0, "Fire"},  {0, RETRO_DEVICE_ANALOG, 0, 0, "Steering"},
                {0, RETRO_DEVICE_JOYPAD, 0, 0, "Fire"},  {0, RETRO_DEVICE_JOYPAD, 0, 8, ""},
                {1, RETRO_DEVICE_JOYPAD, 0, 3, "Start"}, {0, 0, 0, 0, nullptr}};
            input.set_descriptors(descriptors);
            auto visible = input.visible_bindings(0);
            require(visible.size() == 2 && visible[0] == button(0) && visible[1] == axis(0, 0) &&
                        input.visible_bindings(1).size() == 1 && input.visible_bindings(2).empty(),
                    "Bindings were not filtered by core descriptors, player and nonempty labels");
            input.reset_player(0);
            require(input.visible_bindings(0).size() == 2, "Reset revealed generic bindings");
            auto snapshot = neutral();
            input.binding(0, button(8)).positive = {{InputKind::Button, "@xinput", 8, 0}};
            snapshot.controllers[0].buttons[8] = true;
            input.apply_snapshot(snapshot);
            require(input.state(0, RETRO_DEVICE_JOYPAD, 0, 8) == 1,
                    "Hiding a binding changed emulation input state");
            input.set_controller(0, RETRO_DEVICE_NONE);
            require(input.visible_bindings(0).empty(), "Disconnected player still showed controls");
            input.set_controller(0, RETRO_DEVICE_JOYPAD);
            const retro_input_descriptor replacement[] = {{0, RETRO_DEVICE_JOYPAD, 0, 3, "New start"},
                                                          {0, 0, 0, 0, nullptr}};
            input.set_descriptors(replacement);
            require(input.visible_bindings(0).size() == 1 && input.visible_bindings(0)[0] == button(3) &&
                        input.visible_bindings(1).empty(),
                    "Old core descriptors remained visible after replacement");
            input.set_descriptors(nullptr);
            require(input.visible_bindings(0).empty(), "Cleared descriptor list retained visible bindings");
            input.end_core();
            require(input.visible_bindings(0).size() == 16, "Closing a core did not restore global editing");
        }
        {
            std::ofstream legacy(root / L"legacy.cfg");
            for (unsigned i = 0; i < 16; ++i)
                legacy << int('A' + i) << ' ';
            for (int i = 0; i < 16; ++i)
                legacy << i << ' ';
            legacy.close();
            InputProfile profile;
            std::string error;
            require(load_input_profile(root / L"legacy.cfg", profile, error), error.c_str());
            bool migrated = false;
            for (const auto &source : profile.players[0].bindings[0].positive)
                if (source.kind == InputKind::Key && source.code == 'A')
                    migrated = true;
            require(migrated, "Original numeric input.cfg keyboard bindings were not migrated");
            profile.device_names["dinput:persistent-guid"] = "My custom controller";
            profile.assignments["dinput:persistent-guid"] = 5;
            require(save_input_profile(root / L"roundtrip.cfg", profile, error), error.c_str());
            InputProfile restored;
            require(load_input_profile(root / L"roundtrip.cfg", restored, error) &&
                        restored.device_names["dinput:persistent-guid"] == "My custom controller" &&
                        restored.assignments["dinput:persistent-guid"] == 5,
                    "Device names or multi-player assignments were not persisted");
            Input input;
            input.profile = restored;
            require(input.source_name({InputKind::Button, "dinput:persistent-guid", 3, 0}) == "Button 4",
                    "Disconnected binding must display the button number");
            auto snapshot = neutral();
            snapshot.controllers.back().button_names[3] = "Trigger";
            snapshot.controllers.back().axis_names[2] = "Throttle";
            input.apply_snapshot(snapshot);
            require(input.binding_name({{InputKind::Button, "dinput:test-guid", 3, 0},
                                        {InputKind::Button, "xinput:0", 7, 0},
                                        {InputKind::Hat, "@dinput", 0, 1}}) == "Trigger / D-pad right / D-pad 1 right",
                    "Alternate bindings must show only button and D-pad labels");
            require(input.source_name({InputKind::Axis, "dinput:test-guid", 2, 1}) == "Throttle (positive direction)" &&
                        input.source_name({InputKind::Axis, "@xinput", 0, -1}) == "Left stick X (negative direction)",
                    "Axis bindings must show the axis and direction");
            ImGui::CreateContext();
            auto &io = ImGui::GetIO();
            io.IniFilename = nullptr;
            io.DisplaySize = ImVec2(1280, 900);
            io.DeltaTime = 1.0f / 60;
            unsigned char *pixels;
            int width, height;
            io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
            for (unsigned i = 0; i < 3; ++i) {
                if (i == 1) {
                    input.begin_core(root / L"ui-core.dll", {});
                    const retro_input_descriptor descriptors[] = {
                        {0, RETRO_DEVICE_JOYPAD, 0, 0, "Fire"}, {0, 0, 0, 0, nullptr}};
                    input.set_descriptors(descriptors);
                } else if (i == 2)
                    input.set_descriptors(nullptr);
                ImGui::NewFrame();
                ImGui::Begin("Settings");
                draw_input_settings(input);
                ImGui::End();
                ImGui::Render();
            }
            ImGui::DestroyContext();
        }
        {
            Input input;
            input.load_configuration(root / L"four-player-scopes");
            input.begin_core(root / L"four-player-core.dll", root / L"game-a.rom");
            require(input_players == 4 && input.player_count() == 4,
                    "Standalone input must be limited to four players");
            input.binding(0, axis(0, 0)).sensitivity = 75;
            input.binding(1, axis(0, 0)).sensitivity = 80;
            require(input.set_game_input(0, true), "Could not enable player game bindings");
            input.binding(0, axis(0, 0)).sensitivity = 35;
            input.binding(1, axis(0, 0)).sensitivity = 65;
            std::string error;
            require(input.save_player_configuration(error), error.c_str());
            input.end_core();
            input.begin_core(root / L"four-player-core.dll", root / L"game-a.rom");
            require(input.uses_game_input(0) && !input.uses_game_input(1) &&
                        input.binding(0, axis(0, 0)).sensitivity == 35 &&
                        input.binding(1, axis(0, 0)).sensitivity == 65,
                    "Per-player game/core bindings did not restore independently");
            input.end_core();
            input.begin_core(root / L"four-player-core.dll", root / L"game-b.rom");
            require(!input.uses_game_input(0) && input.binding(0, axis(0, 0)).sensitivity == 75 &&
                        input.binding(1, axis(0, 0)).sensitivity == 65,
                    "One player's game bindings leaked to the core or another game");
            input.end_core();
            input.begin_core(root / L"four-player-core.dll", root / L"game-a.rom");
            require(input.set_game_input(0, false) && input.binding(0, axis(0, 0)).sensitivity == 75,
                    "Selecting Core did not restore that player's core bindings");
            input.end_core();
            input.begin_core(root / L"four-player-core.dll", root / L"game-a.rom");
            require(!input.uses_game_input(0), "Core selection did not persist for the player");
            std::ofstream(root / L"sixteen-player.input") <<
                "WINWEG_INPUT 2\nASSIGN \"keyboard\" 65535\nPORT 15 1\n"
                "BIND 15 1 0 0 0 100 24 1000 100 50 0 0\n"
                "SOURCE 15 1 0 0 0 0 \"keyboard\" 65 0\nPORT 0 1\n";
            InputProfile migrated;
            require(load_input_profile(root / L"sixteen-player.input", migrated, error) &&
                        migrated.assignments["keyboard"] == 15,
                    "Legacy profiles must load while dropping players above four");
        }
        std::puts("PASS native input: shared controllers/players, alternate bindings, digital/mouse sticks, "
                  "analog directions, sensitivity/inversion/deadzone, capture/release, profiles, metadata, "
                  "keyboard, pointer, multitouch and lightgun");
        return 0;
    } catch (const std::exception &failure) {
        std::fprintf(stderr, "FAIL: %s\n", failure.what());
        return 1;
    }
}
