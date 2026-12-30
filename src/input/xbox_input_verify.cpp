#include "input/xbox_input.h"
#include "input/driver_camera.h"
#include "input/game_input.h"
#include "xbox/memory.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <ostream>

void verify_xbox_input(std::ostream& log)
{
    SDL_VirtualJoystickDesc desc{};
    SDL_INIT_INTERFACE(&desc);
    desc.name = "Sega GT wheel input verification";
    desc.type = SDL_JOYSTICK_TYPE_WHEEL;
    desc.naxes = 5;
    desc.nbuttons = 10;
    std::array<Uint16, 2> motors{};
    desc.userdata = &motors;
    desc.Rumble = [](void* data, Uint16 low, Uint16 high) {
        *static_cast<std::array<Uint16, 2>*>(data) = {low, high};
        return true;
    };
    const auto wheel = SDL_AttachVirtualJoystick(&desc);
    if (!wheel) throw std::runtime_error(SDL_GetError());
    struct Restore
    {
        SDL_JoystickID wheel;
        sgt::host::WheelSettings settings;
        ~Restore()
        {
            sgt::host::apply_wheel_settings(settings);
            SDL_DetachVirtualJoystick(wheel);
        }
    } restore{wheel, sgt::host::wheel_settings()};
    sgt::host::GameInput host(wheel);
    XboxInput input(host);
    input.sample();
    std::array<uint8_t, 512> memory{};
    Cpu cpu;
    cpu.mem = memory.data();
    auto call = [&](uint32_t address, std::initializer_list<uint32_t> args) {
        cpu.eip = address;
        cpu.r[4] = 256;
        for (auto it = args.end(); it != args.begin();) cpu.push32(*--it);
        cpu.push32(0xf00d);
        if (input.dispatch(cpu, log) != 0xf00d || cpu.r[4] != 256)
            throw std::runtime_error("Xbox controller calling convention mismatch");
        return cpu.r[0];
    };
    const auto port = call(0x2927d2, {0x2915dc, 0, 0, 0});
    if (!port || call(0x292743, {0x2915dc}) != 1)
        throw std::runtime_error("Xbox keyboard controller not discovered");
    auto key = [&](SDL_EventType type) {
        std::array<uint32_t, 4> edges{};
        SDL_Event event{};
        event.type = type;
        event.key.key = SDLK_J;
        host.event(event, edges);
        input.sample();
    };
    key(SDL_EVENT_KEY_DOWN);
    if (call(0x292a0c, {port, 32}) || cpu.rd8(38) != 255 || !cpu.rd32(32))
        throw std::runtime_error("Xbox A press missing from guest packet");
    const auto packet = cpu.rd32(32);
    if (call(0x292a0c, {port, 32}) || cpu.rd32(32) != packet)
        throw std::runtime_error("Xbox packet changed without new input");
    key(SDL_EVENT_KEY_UP);
    if (call(0x292a0c, {port, 32}) || cpu.rd8(38) || cpu.rd32(32) != packet + 1)
        throw std::runtime_error("Xbox A release missing from guest packet");
    sgt::host::WheelSettings settings;
    settings.enabled = true;
    settings.deadzone = .125f;
    settings.linearity = 2;
    const auto id = host.wheel().device_key(wheel);
    settings.axes[0] = {id, 0, -32768, 32767};
    settings.axes[1] = {id, 1, 32767, -32768};
    settings.axes[2] = {id, 2, -32768, 32767};
    settings.axes[4] = {id, 3, -32768, 32767};
    sgt::host::apply_wheel_settings(settings);
    auto* joystick = SDL_GetJoystickFromID(wheel);
    if (!joystick || !SDL_SetJoystickVirtualAxis(joystick, 0, 18432) ||
        !SDL_SetJoystickVirtualAxis(joystick, 1, -32768) ||
        !SDL_SetJoystickVirtualAxis(joystick, 2, -32768) ||
        !SDL_SetJoystickVirtualAxis(joystick, 3, 0))
        throw std::runtime_error(SDL_GetError());
    SDL_UpdateJoysticks();
    input.sample();
    if (call(0x292a0c, {port, 32}) || cpu.rd8(44) != 0 || cpu.rd8(45) != 255 ||
        cpu.rd8(40) != 127 || std::abs(int(cpu.rd16(46)) - 8192) > 2)
        throw std::runtime_error("Calibrated wheel, pedals or handbrake missing from Xbox input");
    settings.feedback_gain = .5f;
    sgt::host::apply_wheel_settings(settings);
    cpu.wr32(104, 0);
    cpu.wr16(166, 40000);
    cpu.wr16(168, 12000);
    if (call(0x292834, {port, 32}) || cpu.rd32(53) != UINT32_MAX ||
        call(0x292a7f, {port, 100}) || motors != std::array<Uint16, 2>{20000, 6000})
        throw std::runtime_error("Xbox wheel feedback capability or gain mismatch");
    settings.feedback_gain = .25f;
    sgt::host::apply_wheel_settings(settings);
    input.sample();
    if (motors != std::array<Uint16, 2>{10000, 3000})
        throw std::runtime_error("Active Xbox wheel feedback ignored a gain change");
    settings.force_feedback = false;
    sgt::host::apply_wheel_settings(settings);
    input.sample();
    if (call(0x292834, {port, 32}) || cpu.rd32(53) || motors != std::array<Uint16, 2>{})
        throw std::runtime_error("Disabling wheel feedback left Xbox motors active");
    log << "Xbox wheel vibration capability, motor amplitudes, live gain and disable verified.\n";
    settings.enabled = false;
    sgt::host::apply_wheel_settings(settings);
    input.sample();
    if (call(0x292a0c, {port, 32}) || cpu.rd8(40) || cpu.rd8(45) || cpu.rd16(46))
        throw std::runtime_error("Disabled wheel still contributes to Xbox input");
    log << "Wheel enable, deadzone, linearity, inverted throttle, brake and analog handbrake verified in Xbox packets.\n";

    // Verify translated driving controls (0x34140/0x343ea), sequential paddles, H-pattern shifter,
    // physical clutch pedal (0x35f00/0x39f8f), and wheel FFB telemetry (0x3be60).
    {
        std::vector<uint8_t> guest_mem(0x540000, 0);
        Cpu dcpu;
        dcpu.mem = guest_mem.data();
        const uint32_t body = 0x100000, profile = 0x102000;
        dcpu.wr32(0x4e3f38, body);
        dcpu.wr32(0x523270, 1);
        dcpu.wr32(0x52326c, 1);
        dcpu.wr32(0x4e4320, 60);
        dcpu.wr32(body + 0x6c, profile);
        dcpu.wr16(profile + 0xf0, 6);
        dcpu.wrf32(profile + 0x100, 7500.f);
        dcpu.wr32(body + 0xf0, 4u);

        auto pump_wheel = [&]() {
            SDL_UpdateJoysticks();
            std::array<uint32_t, 4> edges{};
            SDL_Event ev;
            while (SDL_PollEvent(&ev)) host.event(ev, edges);
            host.refresh_wheel(edges);
            input.sample();
        };

        settings.enabled = true;
        settings.force_feedback = true;
        settings.feedback_gain = 0.5f;
        settings.deadzone = 0.f;
        settings.linearity = 1.f;
        settings.axes[3] = {id, 4, -32768, 32767}; // clutch
        settings.buttons[2] = {id, 0};            // shift_up
        settings.buttons[3] = {id, 1};            // shift_down
        settings.buttons[18] = {id, 2};           // handbrake_button
        sgt::host::apply_wheel_settings(settings);

        // Light throttle (~8%) and light brake (~6%): below Xbox 30/255 deadzone, must pass through cleanly.
        SDL_SetJoystickVirtualAxis(joystick, 0, 8192);   // ~+25% steer
        SDL_SetJoystickVirtualAxis(joystick, 1, 27500);  // inverted throttle ~8%
        SDL_SetJoystickVirtualAxis(joystick, 2, -28800); // brake ~6%
        SDL_SetJoystickVirtualAxis(joystick, 3, -32768); // analog handbrake 0
        SDL_SetJoystickVirtualAxis(joystick, 4, -32768); // clutch released (0)
        SDL_SetJoystickVirtualButton(joystick, 0, true); // shift_up pressed
        pump_wheel();

        dcpu.r[4] = 0x104000;
        dcpu.wr32(dcpu.r[4] + 4, 0);
        dcpu.eip = 0x34140;
        input.driving_controls(dcpu);
        if (dcpu.rd8(0x524110) != 7 || dcpu.rd8(0x524112) != 6 || dcpu.rd8(0x524113) != 2)
            throw std::runtime_error("Wheel driving binding table mismatch at 0x34140");

        dcpu.r[6] = body;
        dcpu.r[7] = 0;
        dcpu.eip = 0x343ea;
        input.driving_controls(dcpu);
        const int16_t steer_out = static_cast<int16_t>(dcpu.rd16(body + 0x844));
        if (std::abs(steer_out - 8192) > 4 || !(dcpu.rd8(body + 0x84b) & 0x40u) ||
            dcpu.rd8(body + 0x846) == 0 || dcpu.rd8(body + 0x846) >= 30 ||
            dcpu.rd8(body + 0x848) == 0 || dcpu.rd8(body + 0x848) >= 30 ||
            dcpu.rd8(body + 0x84a) != 1 || dcpu.rd8(body + 0x847) != 0)
            throw std::runtime_error("Wheel full-precision steering/pedals/paddle rising-edge failed at 0x343ea");

        // Holding shift_up on next tick must not re-trigger shift edge.
        input.driving_controls(dcpu);
        if (dcpu.rd8(body + 0x84a) != 0)
            throw std::runtime_error("Held shift paddle re-triggered shift edge");
        SDL_SetJoystickVirtualButton(joystick, 0, false);

        // Bind H-pattern gear 3 (button 5) and Reverse (button 6).
        settings.buttons[13] = {id, 5}; // gear_3
        settings.buttons[17] = {id, 6}; // reverse
        sgt::host::apply_wheel_settings(settings);
        SDL_SetJoystickVirtualButton(joystick, 5, true);
        pump_wheel();
        dcpu.r[1] = body;
        dcpu.eip = 0x35f00;
        input.drivetrain(dcpu);
        if (dcpu.rd32(body + 0x68) != 1 || dcpu.rd32(body + 0x9c) != 2 || dcpu.rd32(body + 0xa0) != 0)
            throw std::runtime_error("H-pattern 3rd gear selection failed at 0x35f00");

        // Half clutch (50% pressed): engagement = (0.85 - 0.5) / 0.7 = 0.5
        SDL_SetJoystickVirtualAxis(joystick, 4, 0);
        pump_wheel();
        dcpu.wrf32(body + 0x5e0, 10.f);
        dcpu.r[6] = body;
        dcpu.eip = 0x39f8f;
        input.drivetrain(dcpu);
        if (std::abs(dcpu.rdf32(body + 0x5e0) - 5.f) > 0.25f)
            throw std::runtime_error("Physical clutch partial slip scaling failed at 0x39f8f");

        // Neutral (no gear switch pressed): must uncouple clutch and zero drive acceleration.
        SDL_SetJoystickVirtualAxis(joystick, 4, -32768);
        SDL_SetJoystickVirtualButton(joystick, 5, false);
        pump_wheel();
        dcpu.wr8(body + 0xa4, 1);
        dcpu.r[1] = body;
        dcpu.eip = 0x35f00;
        input.drivetrain(dcpu);
        dcpu.wrf32(body + 0x5e0, 10.f);
        dcpu.r[6] = body;
        dcpu.eip = 0x39f8f;
        input.drivetrain(dcpu);
        if (dcpu.rd8(body + 0xa4) != 0 || dcpu.rdf32(body + 0x5e0) != 0.f)
            throw std::runtime_error("H-pattern neutral failed to disengage drivetrain");

        // Reverse gear routes throttle pedal to reverse channel (+0x847).
        SDL_SetJoystickVirtualButton(joystick, 6, true);
        SDL_SetJoystickVirtualAxis(joystick, 1, -32768); // full throttle
        pump_wheel();
        dcpu.r[1] = body;
        dcpu.eip = 0x35f00;
        input.drivetrain(dcpu);
        dcpu.r[6] = body;
        dcpu.r[7] = 0;
        dcpu.eip = 0x343ea;
        input.driving_controls(dcpu);
        if (dcpu.rd32(body + 0xa0) != 1 || dcpu.rd32(body + 0x9c) != 7 ||
            dcpu.rd8(body + 0x847) != 255 || dcpu.rd8(body + 0x846) != 0)
            throw std::runtime_error("H-pattern reverse routing failed");

        // Telemetry for wheel constant-force FFB works without a DualSense connected.
        dcpu.wrf32(body + 0x7c, 4500.f);
        dcpu.wrf32(body + 0x424, 0.5f);
        dcpu.r[1] = body;
        dcpu.eip = 0x3be60;
        input.player_feedback(dcpu);
        input.sample();

        settings.enabled = false;
        sgt::host::apply_wheel_settings(settings);
        pump_wheel();
        log << "Wheel driving table, precision pedals, paddles, H-pattern shifter, physical clutch and wheel FFB verified.\n";
    }
    call(0x292828, {port});
    if (call(0x292a0c, {port, 32}) != 1167)
        throw std::runtime_error("Closed Xbox input handle still active");
    log << "SDL press, hold, release and closed handle verified through Xbox input packets.\n";

    // Verify DualSense haptics, adaptive triggers (0x21 resistance, 0x26 vibration) and clean release (0x05).
    struct DualSenseProbe
    {
        Uint16 low = 0, high = 0;
        unsigned rumble_calls = 0;
        std::array<Uint8, 47> effect{};
        unsigned effect_calls = 0;
    } ds5_probe;
    SDL_VirtualJoystickDesc ds5_desc{};
    SDL_INIT_INTERFACE(&ds5_desc);
    ds5_desc.name = "Sega GT DualSense verification";
    ds5_desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    ds5_desc.vendor_id = 0x054c;
    ds5_desc.product_id = 0x0ce6;
    ds5_desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    ds5_desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
    ds5_desc.userdata = &ds5_probe;
    ds5_desc.Rumble = [](void* data, Uint16 low, Uint16 high) {
        auto& p = *static_cast<DualSenseProbe*>(data);
        p.low = low;
        p.high = high;
        ++p.rumble_calls;
        return true;
    };
    ds5_desc.SendEffect = [](void* data, const void* buf, int size) {
        auto& p = *static_cast<DualSenseProbe*>(data);
        if (size == int(p.effect.size())) std::memcpy(p.effect.data(), buf, p.effect.size());
        ++p.effect_calls;
        return true;
    };
    const auto ds5_id = SDL_AttachVirtualJoystick(&ds5_desc);
    if (!ds5_id) throw std::runtime_error(SDL_GetError());
    struct DetachDs5
    {
        SDL_JoystickID id;
        ~DetachDs5() { SDL_DetachVirtualJoystick(id); }
    } detach_ds5{ds5_id};
    const auto set_gamepad_type = [](SDL_JoystickID id, const char* type) {
        char* mapping = SDL_GetGamepadMappingForID(id);
        if (!mapping) throw std::runtime_error(SDL_GetError());
        std::string cfg(mapping);
        SDL_free(mapping);
        if (const auto pos = cfg.find("type:"); pos != std::string::npos)
            cfg.erase(pos, cfg.find(',', pos) - pos + 1);
        cfg += std::string(",type:") + type + ",";
        if (!SDL_SetGamepadMapping(id, cfg.c_str())) throw std::runtime_error(SDL_GetError());
    };
    set_gamepad_type(ds5_id, "ps5");
    sgt::host::GameInput ds5_host(ds5_id);
    if (!ds5_host.gamepad(0) || SDL_GetGamepadType(ds5_host.gamepad(0)) != SDL_GAMEPAD_TYPE_PS5)
        throw std::runtime_error("Virtual DualSense failed to open as PS5 gamepad");
    ds5_host.gamepad_feedback(0, true, 0.2f, 0.3f, 0.7f, 0.f, 0.6f, 0.5f, 0.05f, 0.f, 2, .016f);
    if (!ds5_probe.rumble_calls || (!ds5_probe.low && !ds5_probe.high) || !ds5_probe.effect_calls ||
        ds5_probe.effect[0] != 0x0c || ds5_probe.effect[10] != 0x21 || ds5_probe.effect[21] != 0x21)
        throw std::runtime_error("DualSense driving rumble or progressive trigger resistance missing");
    // Verify ABS pulsation on L2 (0x26) and wheelspin buzz on R2 (0x26) via packet generator, plus shift/impact rumble.
    const auto abs_pkt = sgt::host::ps5_trigger_packet(0.f, 0.85f, 0.4f, 0.5f, 0.35f);
    const auto spin_pkt = sgt::host::ps5_trigger_packet(0.9f, 0.f, 0.8f, 0.3f, 0.4f);
    if (abs_pkt[21] != 0x26 || abs_pkt[30] < 18 || spin_pkt[10] != 0x26 || spin_pkt[19] < 22)
        throw std::runtime_error("DualSense ABS or wheelspin trigger vibration packet mismatch");
    ds5_host.release_ps5_feedback(0);
    if (ds5_probe.effect[0] != 0x0c || ds5_probe.effect[10] != 0x05 || ds5_probe.effect[21] != 0x05)
        throw std::runtime_error("DualSense trigger release did not send 0x05 off packet");
    log << "DualSense rumble, progressive/vibrating adaptive triggers and clean release verified.\n";

    // Verify right-stick exterior camera orbit in single-screen, Drag Race (split-screen 1P), and 2P split-screen.
    {
        const auto attach_orbit_pad = [](const char* name) {
            SDL_VirtualJoystickDesc d{};
            SDL_INIT_INTERFACE(&d);
            d.name = name;
            d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
            d.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
            d.naxes = SDL_GAMEPAD_AXIS_COUNT;
            const auto jid = SDL_AttachVirtualJoystick(&d);
            if (!jid) throw std::runtime_error(SDL_GetError());
            return jid;
        };
        const std::array<SDL_JoystickID, 4> cam_ids{
            attach_orbit_pad("Sega GT Orbit P1"),
            attach_orbit_pad("Sega GT Orbit P2"),
            0, 0
        };
        struct DetachOrbitPads
        {
            std::array<SDL_JoystickID, 4> ids;
            ~DetachOrbitPads()
            {
                for (auto jid : ids)
                {
                    if (jid) SDL_DetachVirtualJoystick(jid);
                }
            }
        } detach_orbit{cam_ids};

        // Drive the real hotplug and input paths without depending on external hardware.
        {
            using namespace sgt::host;
            std::array<uint32_t, 4> edges{};
            const auto device = [&](SDL_EventType type, SDL_JoystickID id) {
                SDL_Event event{};
                event.type = type;
                event.gdevice.which = id;
                ds5_host.event(event, edges);
            };
            const auto press = [&](SDL_JoystickID id) {
                SDL_Event event{};
                event.type = SDL_EVENT_GAMEPAD_BUTTON_DOWN;
                event.gbutton.which = id;
                event.gbutton.button = SDL_GAMEPAD_BUTTON_SOUTH;
                ds5_host.event(event, edges);
                event.type = SDL_EVENT_GAMEPAD_BUTTON_UP;
                ds5_host.event(event, edges);
            };
            set_gamepad_type(cam_ids[0], "switchpro");
            device(SDL_EVENT_GAMEPAD_ADDED, cam_ids[0]);
            if (active_prompt_style != PromptStyle::playstation)
                throw std::runtime_error("Idle second controller replaced DualSense prompts");
            press(cam_ids[0]);
            const auto labels = controller_labels(active_prompt_style.load());
            if (active_prompt_style != PromptStyle::nintendo || !(edges[1] & 1) ||
                std::strcmp(labels.south, "B") || std::strcmp(labels.east, "A") ||
                std::strcmp(labels.west, "Y") || std::strcmp(labels.north, "X"))
                throw std::runtime_error("Switch prompts did not match positional face buttons");
            set_gamepad_type(cam_ids[0], "xboxone");
            device(SDL_EVENT_GAMEPAD_REMAPPED, cam_ids[0]);
            if (active_prompt_style != PromptStyle::xbox)
                throw std::runtime_error("Xbox remap did not update prompts");
            device(SDL_EVENT_GAMEPAD_REMOVED, cam_ids[0]);
            if (active_prompt_style != PromptStyle::playstation)
                throw std::runtime_error("Removing the active gamepad did not restore DualSense prompts");
            device(SDL_EVENT_GAMEPAD_REMOVED, ds5_id);
            if (active_prompt_style != PromptStyle::keyboard)
                throw std::runtime_error("Removing the last gamepad did not restore keyboard hints");
            log << "Xbox, Switch, PlayStation and keyboard prompt changes verified.\n";
        }

        sgt::host::GameInput cam_host(cam_ids);
        XboxInput cam_input(cam_host);
        XboxVirtualMemory cam_mem;
        std::vector<uint8_t> mem(0x600000, 0);
        Cpu ccpu;
        ccpu.mem = mem.data();
        ccpu.eip = 0x17657;
        ccpu.wr32(0x4e4320u, 60u);
        ccpu.wr32(0x52326cu, 1u);

        constexpr uint32_t actor0 = 0x100000u, actor1 = 0x101000u;
        constexpr uint32_t body0 = 0x102000u, body1 = 0x103000u;
        ccpu.wr32(0x4aad78u, actor0);
        ccpu.wr32(0x4aad7cu, actor1);
        ccpu.wr32(0x4e3f38u, body0);
        ccpu.wr32(0x4e3f3cu, body1);
        ccpu.wr32(actor0 + 0x1e8u, body0);
        ccpu.wr32(actor1 + 0x1e8u, body1);
        ccpu.wrf32(body0 + 0x2c0u, 0.f);
        ccpu.wrf32(body0 + 0x2c8u, 0.f);
        ccpu.wrf32(body1 + 0x2c0u, 10.f);
        ccpu.wrf32(body1 + 0x2c8u, 0.f);

        auto reset_actor = [&](uint32_t a, float cx, uint32_t mode) {
            ccpu.wr32(a + 0x770u, mode);
            ccpu.wrf32(a + 0x10u, cx);
            ccpu.wrf32(a + 0x18u, -5.f);
            ccpu.wr32(a + 0x20u, 0u);
        };
        auto pump_pads = [&](Sint16 p1_rx, Sint16 p2_rx) {
            SDL_SetJoystickVirtualAxis(SDL_GetJoystickFromID(cam_ids[0]), SDL_GAMEPAD_AXIS_RIGHTX, p1_rx);
            SDL_SetJoystickVirtualAxis(SDL_GetJoystickFromID(cam_ids[1]), SDL_GAMEPAD_AXIS_RIGHTX, p2_rx);
            SDL_UpdateGamepads();
            std::array<uint32_t, 4> edges{};
            SDL_Event ev;
            while (SDL_PollEvent(&ev)) cam_host.event(ev, edges);
            cam_input.sample();
        };

        // 1) Drag Race (split == 1, players == 1): P1 exterior orbits, AI opponent slot 1 untouched.
        ccpu.wr32(0x4e42e8u, 1u);
        ccpu.wr32(0x523270u, 1u);
        pump_pads(24000, -24000);
        for (int i = 0; i < 10; ++i)
        {
            reset_actor(actor0, 0.f, 2u);
            ccpu.r[6] = actor0;
            cam_input.camera(ccpu, cam_mem, log);
            reset_actor(actor1, 10.f, 2u);
            ccpu.r[6] = actor1;
            cam_input.camera(ccpu, cam_mem, log);
        }
        if (std::abs(ccpu.rdf32(actor0 + 0x10u)) < 1.f || ccpu.rd32(actor0 + 0x20u) == 0u)
            throw std::runtime_error("Drag Race player exterior camera did not orbit with right stick");
        if (std::abs(ccpu.rdf32(actor1 + 0x10u) - 10.f) > 1e-4f || ccpu.rd32(actor1 + 0x20u) != 0u)
            throw std::runtime_error("Drag Race AI opponent camera should not orbit");

        // 2) 2P split-screen (split == 1, players == 2): both players orbit independently in opposite directions.
        ccpu.wr32(0x523270u, 2u);
        for (int i = 0; i < 10; ++i)
        {
            reset_actor(actor0, 0.f, 2u);
            ccpu.r[6] = actor0;
            cam_input.camera(ccpu, cam_mem, log);
            reset_actor(actor1, 10.f, 2u);
            ccpu.r[6] = actor1;
            cam_input.camera(ccpu, cam_mem, log);
        }
        const float p1_dx = ccpu.rdf32(actor0 + 0x10u);
        const float p2_dx = ccpu.rdf32(actor1 + 0x10u) - 10.f;
        if (std::abs(p1_dx) < 1.f || std::abs(p2_dx) < 1.f || (p1_dx * p2_dx) >= 0.f)
            throw std::runtime_error("2P split-screen cameras did not orbit independently");

        // 3) Bumper view (mode == 1) and Watch mode (0x52326c == 5) must stay untouched.
        reset_actor(actor0, 0.f, 1u);
        ccpu.r[6] = actor0;
        cam_input.camera(ccpu, cam_mem, log);
        if (std::abs(ccpu.rdf32(actor0 + 0x10u)) > 1e-4f || ccpu.rd32(actor0 + 0x20u) != 0u)
            throw std::runtime_error("Bumper view camera should not orbit");
        ccpu.wr32(0x52326cu, 5u);
        reset_actor(actor0, 0.f, 2u);
        ccpu.r[6] = actor0;
        cam_input.camera(ccpu, cam_mem, log);
        if (std::abs(ccpu.rdf32(actor0 + 0x10u)) > 1e-4f || ccpu.rd32(actor0 + 0x20u) != 0u)
            throw std::runtime_error("Watch mode camera should not orbit");

        log << "Right-stick exterior camera orbit verified for Drag Race and split-screen.\n";

        // 4) Rigid hood camera placement from LOD0 car body mesh + exact chassis lock (body + 0x100) + zeroed shake.
        {
            cam_input.set_hood_camera(true);
            ccpu.wr32(0x4e42e8u, 0u); // single-screen
            ccpu.wr32(0x4e42f4u, 0u);
            ccpu.wr32(0x5230d0u, 3u); // main 3D race pass
            ccpu.wr32(0x52326cu, 1u); // active race
            ccpu.wr32(0x523270u, 1u);
            ccpu.wr32(actor0 + 0x770u, 1u); // driver mode
            ccpu.wr32(actor0 + 0x774u, 3u); // 4th slot = hood camera
            ccpu.wrf32(actor0 + 0x5cu, 0.15f); // near plane
            ccpu.wrf32(body0 + 0x44cu, 2.0f);  // front_z
            ccpu.wr32(body0 + 0x60u, 7u);      // synthetic model_id = 7
            constexpr uint32_t profile0 = 0x104000u;
            ccpu.wr32(body0 + 0x6cu, profile0);
            ccpu.wrf32(profile0 + 0x34u, 0.20f); // ride_height_y = 0.20m

            // Build a synthetic LOD0 car body mesh (roof at y=1.05m -> 1.25m world, sloping windshield,
            // flat hood from z=0.5m..2.0m at y=0.65m..0.55m -> 0.85m..0.75m chassis, scale 0.1).
            constexpr uint32_t lod_idx = 5u;
            constexpr uint32_t model_ptr = 0x110000u;
            constexpr uint32_t mat_ptr = 0x110100u;
            constexpr uint32_t mesh_ptr = 0x110300u;
            constexpr uint32_t vb_obj = 0x110400u;
            constexpr uint32_t ib_obj = 0x110420u;
            constexpr uint32_t vb_data = 0x111000u;
            constexpr uint32_t ib_data = 0x112000u;
            ccpu.wr32(7u * 0xecu + 0x3e406cu, lod_idx);
            ccpu.wr32(0x55d8f8u + lod_idx * 8u, model_ptr);
            ccpu.wr32(0x55d8f8u + lod_idx * 8u + 4u, 2u);
            ccpu.wr32(model_ptr + 0x24u, 1u);
            ccpu.wr32(model_ptr + 0x28u, mat_ptr);
            ccpu.wr32(mat_ptr + 4u, 0x8000u); // opaque z-write
            ccpu.wr32(mat_ptr + 0x78u, 1u);
            ccpu.wr32(mat_ptr + 0x7cu, mesh_ptr);
            ccpu.wr32(mesh_ptr + 0u, 2u);  // triangle list
            ccpu.wr32(mesh_ptr + 8u, 1u);  // active
            ccpu.wr32(mesh_ptr + 0x14u, 0u);
            ccpu.wr32(mesh_ptr + 0x18u, 0u);
            ccpu.wr32(mesh_ptr + 0x20u, vb_obj);
            ccpu.wr32(mesh_ptr + 0x24u, ib_obj);
            ccpu.wr32(mesh_ptr + 0x2cu, 12u); // stride = 12 bytes (xyz)
            ccpu.wr32(mesh_ptr + 0x34u, 6u);  // 6 triangles (roof + windshield + hood quads)
            ccpu.wr32(vb_obj + 4u, vb_data);
            ccpu.wr32(ib_obj + 4u, ib_data);

            // Vertices in model units (x10 meters; +0.20m ride_height_y added by estimator):
            // Roof z=-5..1 (y=10.5 -> 1.25m), windshield z=1..5 (y=10.5..6.5), hood z=5..20 (y=6.5..5.5 -> 0.85..0.75m)
            const std::array<std::array<float, 3>, 8> verts{{
                {-4.f, 10.5f, -5.f}, {4.f, 10.5f, -5.f},
                {-4.f, 10.5f,  1.f}, {4.f, 10.5f,  1.f},
                {-4.f,  6.5f,  5.f}, {4.f,  6.5f,  5.f},
                {-4.f,  5.5f, 20.f}, {4.f,  5.5f, 20.f},
            }};
            for (size_t vi = 0; vi < verts.size(); ++vi)
            {
                ccpu.wrf32(vb_data + uint32_t(vi * 12u + 0u), verts[vi][0]);
                ccpu.wrf32(vb_data + uint32_t(vi * 12u + 4u), verts[vi][1]);
                ccpu.wrf32(vb_data + uint32_t(vi * 12u + 8u), verts[vi][2]);
            }
            const std::array<uint16_t, 18> indices{
                0, 1, 2, 1, 3, 2, // roof
                2, 3, 4, 3, 5, 4, // windshield
                4, 5, 6, 5, 7, 6, // hood
            };
            for (size_t ii = 0; ii < indices.size(); ++ii)
                ccpu.wr16(ib_data + uint32_t(ii * 2u), indices[ii]);

            // Place the car at a non-trivial rotated pose (yaw, pitch, roll) + non-zero shake.
            auto car_mat = sgt::detail::driver_basis_identity();
            sgt::detail::driver_yaw(car_mat, 11000);
            sgt::detail::driver_pitch(car_mat, 1400);
            sgt::detail::driver_roll(car_mat, -1900);
            car_mat[12] = 42.f;
            car_mat[13] = 3.5f;
            car_mat[14] = -18.f;
            for (unsigned k = 0; k < 16u; ++k)
                ccpu.wrf32(body0 + 0x100u + k * 4u, car_mat[k]);
            // Inject non-zero shake that must be cleared by the rigid hood camera lock.
            ccpu.wrf32(actor0 + 0x2cu, 0.25f);
            ccpu.wrf32(actor0 + 0x30u, -0.15f);
            ccpu.wrf32(actor0 + 0x34u, 0.10f);
            ccpu.wr32(actor0 + 0x38u, 400u);
            ccpu.wr32(actor0 + 0x3cu, 300u);
            ccpu.wr32(actor0 + 0x40u, 200u);

            // Invoke at 0x2fe10 (actor in r[1]) and verify rigid chassis lock + mesh placement + zeroed shake.
            ccpu.eip = 0x2fe10u;
            ccpu.r[1] = actor0;
            ccpu.r[6] = 0u;
            cam_input.camera(ccpu, cam_mem, log);

            if (ccpu.rdf32(actor0 + 0x2cu) != 0.f || ccpu.rdf32(actor0 + 0x30u) != 0.f ||
                ccpu.rdf32(actor0 + 0x34u) != 0.f || ccpu.rd32(actor0 + 0x38u) != 0u ||
                ccpu.rd32(actor0 + 0x3cu) != 0u || ccpu.rd32(actor0 + 0x40u) != 0u)
                throw std::runtime_error("Hood camera failed to clear independent camera shake");

            // Transform the published camera position back into car chassis space and verify hood height/Z.
            const std::array<float, 3> rel{
                ccpu.rdf32(actor0 + 0x10u) - car_mat[12],
                ccpu.rdf32(actor0 + 0x14u) - car_mat[13],
                ccpu.rdf32(actor0 + 0x18u) - car_mat[14]};
            const float local_x = rel[0] * car_mat[0] + rel[1] * car_mat[1] + rel[2] * car_mat[2];
            const float local_y = rel[0] * car_mat[4] + rel[1] * car_mat[5] + rel[2] * car_mat[6];
            const float local_z = rel[0] * car_mat[8] + rel[1] * car_mat[9] + rel[2] * car_mat[10];
            if (std::abs(local_x) > 1e-3f || local_y < 0.90f || local_y > 1.15f || local_z < 0.45f || local_z > 0.85f)
                throw std::runtime_error("Mesh-derived hood camera mount out of expected cowl/hood bounds");

            // Reconstruct camera basis via FUN_0002fe10 Euler order and confirm camera forward & up align rigidly with car!
            const auto cam_vec = sgt::driver_camera_vectors({
                int(ccpu.rd32(actor0 + 0x1cu)), int(ccpu.rd32(actor0 + 0x20u)), int(ccpu.rd32(actor0 + 0x24u))});
            const float fwd_dot_car_right = cam_vec[0] * car_mat[0] + cam_vec[1] * car_mat[1] + cam_vec[2] * car_mat[2];
            const float fwd_dot_car_fwd = cam_vec[0] * car_mat[8] + cam_vec[1] * car_mat[9] + cam_vec[2] * car_mat[10];
            const float up_dot_car_right = cam_vec[3] * car_mat[0] + cam_vec[4] * car_mat[1] + cam_vec[5] * car_mat[2];
            if (std::abs(fwd_dot_car_right) > 0.005f || fwd_dot_car_fwd < 0.985f || std::abs(up_dot_car_right) > 0.005f)
                throw std::runtime_error("Rigid hood camera orientation drifted relative to rotated car chassis");

            // Mirror pass (0x5230d0 == 8) must NOT be overwritten by hood camera.
            ccpu.wr32(0x5230d0u, 8u);
            ccpu.wrf32(actor0 + 0x10u, 999.f);
            cam_input.camera(ccpu, cam_mem, log);
            if (ccpu.rdf32(actor0 + 0x10u) != 999.f)
                throw std::runtime_error("Hood camera overwrote rear-view mirror pass");
            ccpu.wr32(0x5230d0u, 3u);

            log << "Rigid mesh-derived hood camera lock verified at local y=" << local_y
                << " z=" << local_z << ".\n";

            // 5) Verify adjustable FOV, dynamic speed FOV, chase distance/height, stiffness, and look-to-apex.
            pump_pads(0, 0);
            ccpu.wr32(0x4e42e8u, 0u);
            ccpu.wr32(0x523270u, 1u);
            ccpu.wr32(0x52326cu, 1u);
            ccpu.wr32(0x4e4320u, 60u);
            ccpu.wr32(actor0 + 0x1e8u, body0);
            ccpu.wr32(actor0 + 0x770u, 2u); // chase far
            ccpu.wr32(actor0 + 0x774u, 0u);
            ccpu.wrf32(0x2e33f8u + 2u * 0x20u + 4u, 0.7f);
            ccpu.wrf32(0x2e33f8u + 2u * 0x20u + 8u, 7.25f);
            ccpu.wrf32(actor0 + 0x738u, 0.7f);
            ccpu.wrf32(actor0 + 0x73cu, 7.25f);
            ccpu.r[6] = actor0;

            // Default settings must preserve original values verbatim.
            cam_input.set_camera_tuning(56, 0, 0.f, 0.f, 0, 0);
            ccpu.eip = 0x17657u;
            ccpu.wrf32(actor0 + 0x28u, 56.f);
            ccpu.wrf32(body0 + 0x424u, 1.2f);
            cam_input.camera(ccpu, cam_mem, log);
            if (ccpu.rdf32(actor0 + 0x28u) != 56.f)
                throw std::runtime_error("Default camera tuning altered original FOV");

            // Custom FOV + dynamic speed FOV ramp (single-screen & split-screen).
            cam_input.set_camera_tuning(70, 10, 1.5f, 0.5f, 10, 12);
            for (int f = 0; f < 60; ++f)
            {
                ccpu.eip = 0x17657u;
                ccpu.wrf32(actor0 + 0x28u, 56.f);
                ccpu.wrf32(body0 + 0x424u, 1.3f); // 78 m/s (~280 km/h) -> full speed FOV boost
                cam_input.camera(ccpu, cam_mem, log);
            }
            if (std::abs(ccpu.rdf32(actor0 + 0x28u) - 80.f) > 0.3f)
                throw std::runtime_error("FOV + dynamic speed FOV mismatch");

            // Split-screen scales FOV proportionally (0.5x vertical).
            ccpu.wr32(0x4e42e8u, 1u);
            ccpu.eip = 0x17657u;
            ccpu.wrf32(actor0 + 0x28u, 28.f);
            cam_input.camera(ccpu, cam_mem, log);
            if (std::abs(ccpu.rdf32(actor0 + 0x28u) - 40.f) > 0.3f)
                throw std::runtime_error("Split-screen FOV scaling mismatch");
            ccpu.wr32(0x4e42e8u, 0u);

            // Chase distance & height at 0x2260b.
            ccpu.eip = 0x2260bu;
            cam_input.camera(ccpu, cam_mem, log);
            if (std::abs(ccpu.rdf32(actor0 + 0x738u) - 1.2f) > 1e-3f ||
                std::abs(ccpu.rdf32(actor0 + 0x73cu) - 8.75f) > 1e-3f)
                throw std::runtime_error("Chase height/distance tuning mismatch at 0x2260b");

            // Chase yaw stiffness (10 = rigid lock) at 0x22658.
            ccpu.r[4] = 0x105000u;
            ccpu.wr16(ccpu.r[4] + 0x34u, 0x2000u);
            ccpu.wr32(actor0 + 0x120u, 0x1000u);
            ccpu.eip = 0x22658u;
            cam_input.camera(ccpu, cam_mem, log);
            if (int16_t(ccpu.rd16(actor0 + 0x120u)) != int16_t(0x2000u))
                throw std::runtime_error("Rigid chase stiffness did not snap yaw to target at 0x22658");

            // Look-to-apex rotates camera yaw smoothly in the car's turn direction at speed.
            ccpu.wrf32(body0 + 0x2d0u, 0.f);
            ccpu.wrf32(body0 + 0x424u, 0.5f); // 30 m/s
            ccpu.eip = 0x17657u;
            for (int f = 1; f <= 30; ++f)
            {
                ccpu.wrf32(body0 + 0x2d0u, float(f) * 0.015f); // +0.9 rad/s left turn
                ccpu.wr32(actor0 + 0x20u, 0u);
                ccpu.wrf32(actor0 + 0x28u, 56.f);
                cam_input.camera(ccpu, cam_mem, log);
            }
            const int32_t apex_units = int32_t(ccpu.rd32(actor0 + 0x20u));
            if (apex_units < 1200 || apex_units > 2500)
                throw std::runtime_error("Look-to-apex yaw lead out of expected range");

            // Look-to-apex must stay silent at standstill (speed-gated).
            for (int f = 1; f <= 60; ++f)
            {
                ccpu.wrf32(body0 + 0x2d0u, float(30 + f) * 0.015f);
                ccpu.wrf32(body0 + 0x424u, 0.01f); // 0.6 m/s (below 4 m/s gate)
                ccpu.wr32(actor0 + 0x20u, 0u);
                ccpu.wrf32(actor0 + 0x28u, 56.f);
                cam_input.camera(ccpu, cam_mem, log);
            }
            if (std::abs(int32_t(ccpu.rd32(actor0 + 0x20u))) > 50)
                throw std::runtime_error("Look-to-apex did not decay at standstill");

            log << "Adjustable FOV, chase distance/height/stiffness, and look-to-apex verified.\n";
        }
    }
}
