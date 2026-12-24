# Hooks and patches

Executable addresses below are RVAs from the main exe base. Only modified sites are listed (detours, CALL rewrites, byte patches, IAT/vtable hooks, direct writes).

## Win32 / DirectX imports

Module|Imports
-|-
`kernel32.dll`|`GetProcAddress`, `GetCommandLineA/W`, `Sleep` (XIII, XIII-2)
`api-ms-win-core-processenvironment-l1-1-0.dll`, `l1-2-0.dll`|`GetCommandLineA/W` fallback
`user32.dll`|`ClipCursor`, `SetCursorPos`, `GetCursorPos`, `SetCapture`, `ShowCursor`, `GetAsyncKeyState`, `PeekMessageA/W`
`dinput8.dll`|`DirectInput8Create`
`xinput1_3.dll`|ordinal 2 (`XInputGetState`, LR)
`winmm.dll`|`timeGetTime` (LR)
`d3dx9_43.dll`|`D3DXCreateTexture` (XIII)

## D3D9 / DirectInput vtables

Interface|Slots|Source
-|-|-
`IDirectInput8A`|3 (`CreateDevice`)|[`direct_input.cpp`](../src/input/direct_input/direct_input.cpp)
`IDirectInputDevice8A`|2 (`Release`), 9 (`GetDeviceState`), 10 (`GetDeviceData`)|[`direct_input.cpp`](../src/input/direct_input/direct_input.cpp)
`IDirect3D9`, `IDirect3D9Ex`|16 (`CreateDevice`), 20 (`CreateDeviceEx`)|[`factory_hooks.cpp`](../src/d3d9/device/factory_hooks.cpp)
`IDirect3DDevice9`|2 (`Release`), 13 (`CreateAdditionalSwapChain`), 14 (`GetSwapChain`), 16 (`Reset`), 17 (`Present`), 23 (`CreateTexture`, XIII), 26 (`CreateVertexBuffer`), 37 (`SetRenderTarget`, XIII), 39 (`SetDepthStencilSurface`, XIII), 57 (`SetRenderState`), 59-61 (`StateBlock`), 65 (`SetTexture`), 69 (`SetSamplerState`), 75 (`SetScissorRect`), 83 (`DrawPrimitiveUP`), 84 (`DrawIndexedPrimitiveUP`), 87 (`SetVertexDeclaration`), 89 (`SetFVF`), 91 (`CreateVertexShader`), 92 (`SetVertexShader`), 94 (`SetVertexShaderConstantF`), 98 (`SetVertexShaderConstantB`), 100 (`SetStreamSource`), 102 (`SetStreamSourceFreq`), 104 (`SetIndices`), 106 (`CreatePixelShader`), 107 (`SetPixelShader`), 109 (`SetPixelShaderConstantF`)|[`device_hooks.cpp`](../src/d3d9/device/device_hooks.cpp), [`device_state_hooks.cpp`](../src/d3d9/device/device_state_hooks.cpp), [`device_shader_hooks.cpp`](../src/d3d9/device/device_shader_hooks.cpp), [`hw_pcf.cpp`](../src/game/titles/ff13/rendering/shadows/hw_pcf.cpp)
`IDirect3DDevice9Ex`|121 (`PresentEx`), 132 (`ResetEx`)|[`device_hooks.cpp`](../src/d3d9/device/device_hooks.cpp)
`IDirect3DStateBlock9`|5 (`Apply`)|[`device_state_hooks.cpp`](../src/d3d9/device/device_state_hooks.cpp)

## Add-on `.ini` routing

Replaced in loaded add-on DLLs ([`addon_storage.cpp`](../src/compat/addons/addon_storage.cpp)): `CreateFileA/W`, `GetPrivateProfileInt/String/Section/SectionNames/Struct` (`A/W`), `WritePrivateProfileString/Section/Struct` (`A/W`).

## Shared game hooks

Feature|XIII|XIII-2|LR
-|-|-|-
[Facial animation](../src/game/shared/timing/facial_animation_timing.cpp)|detour `0x7A4F60`|detour `0x5C08E0`|detour `0x596AB0`
[Map navigation timing](../src/game/shared/timing/map_navigation_timing.cpp)|detour `0x5F2D70`, `0x5EEF10`, `0x5EF0E0`, `0x5EF140`|detour `0x482CE0`, `0x480590`, `0x480ED0`|detour `0x43D1B0`, `0x43C6F0`, `0x436D50`, `0x436E10`, `0x436E50`
[Controller scan](../src/game/shared/controllers/controller_hotplug_backend.cpp)|detour `0x422690`, write `0x2411564`, `0x2411574`|detour `0x2A7560`, write `0x212A4A0`, `0x212A4B0`|native rescan call
[Vibration](../src/game/shared/controllers/controller_vibration.cpp)|detour `0x423400`|call `0x2A7215`|call `0x344525`
[Fast mutex](../src/game/shared/timing/fair_mutex.h)|detour `0x409270`, `0x409300`, `0x409330`, `0x409370`, `0x4093B0`, call `0xBFF80D`|detour `0x282DE0`, `0x282E70`, `0x282EA0`, `0x282ED0`, `0x282F00`|detour `0x326850`, `0x326870`, `0x326890`, `0x3268B0`, `0x3268D0`, call `0x601B76`
[AutoSeDebug bypass](../src/game/shared/audio/auto_se_debug_bypass.h)|detour `0x38F3D0`, `0x86B9A0`|detour `0x686C70`, `0x688A70`|detour `0x87AF20`, `0x87AFA0`

## XIII

Feature|Modified RVAs
-|-
[Frame pacing](../src/game/titles/ff13/timing/frame_pacing_runtime.cpp)|patch `0xA8D65F` (5B)
[Step counter correction](../src/game/titles/ff13/timing/step_counter_correction.cpp)|patch `0x21CB5C` (4B)
[Pipelined GPU sync](../src/game/titles/ff13/rendering/gpu_sync_opt.cpp)|detour `0xA8D440`, `0xA8D460`
[SIMD math](../src/game/titles/ff13/rendering/simd_math_opt.cpp)|detour `0x559B0`, `0x55F00`, `0x57750`, `0x310860`, `0x311F40`, `0xB14110`
[Hardware shadow PCF](../src/game/titles/ff13/rendering/shadows/hw_pcf_kernel.cpp)|detour `0xB4A3C0` (experimental)
[Audio filter hang](../src/game/titles/ff13/audio/filter_hang_fix.cpp)|detour `0x8FB350`, `0x8F91A0`
[Task debug ring guard](../src/game/titles/ff13/title_adapter.cpp)|detour `0xC00EC0`
[Motion blending](../src/game/titles/ff13/animation/motion_blend_correction.cpp)|detour `0xB928D0`, `0xB94040`
[Titan route](../src/game/titles/ff13/titan_route_correction.cpp)|detour `0x3D6ED0`, `0x3F1470`, `0x3DFB41`, call `0x1CD4C1`
[Cutscene terminal frames](../src/game/titles/ff13/timing/cutscene_terminal_frame.cpp)|detour `0xBDE310`, `0xBAE200`, `0xBA4AC0`, `0xBA4270`, `0xBAE100`, `0x724290`, `0x720B30`, `0x71EA40`, `0xBDC2A0`, `0x71F970`
[Prompt mode](../src/game/titles/ff13/ui/prompts/prompt_mode_manager.cpp)|detour `0x41FBE0`, `0xAC3230`, signature match (`+0x0`, `+0x1E0`, `+0x2B0`), write `0x2426BF4`
[Prompt layout](../src/game/titles/ff13/ui/prompts/prompt_layout_registry.cpp)|detour `0x6929D0`, `0x680090`, vtable[0] `0xD9FEA8`
[High-res UI clipping](../src/game/titles/ff13/ui/scissor_fix.cpp)|patch `0x61654C`, `0x616571`, `0x616596`, `0x6165BB` (3B), `0x572B26` (5B), `0x668DE9` (4B), `0x668E1E`, `0x668E56`, `0x668E91` (7B)
[Add-on notification](../src/game/titles/ff13/ui/addon_notification.cpp)|detour `0x7DDFB0`, `0x60B7F0`, `0x5F74C0`
[Language override](../src/game/shared/language_override.cpp)|IAT `kernel32!Sleep`, write `0x22A19B8`, `0x22A19BC`, `0x243E361`
[Camera aspect, FOV & res](../src/game/titles/ff13/camera/aspect_ratio.cpp)|detour `0x3BC690`, `0x3BC160`, `0x3BEBC0`, `0x8E3C70`; 2B patches `0xAC1E7A`, `0xAC1E9D`, `0xAC1EAB`, `0xAC1F4C`, `0xAC1F58`, `0xAC2348`, `0xAC2357`, `0xAC4C6C`, `0xAC4C78`, `0xAC4D4C`, `0xAC4D58`, `0xAC528C`, `0xAC5298`
[Any-aspect GUI & minimap](../src/game/titles/ff13/ui/gui_aspect.cpp)|detour `0x4FB590`, `0xA988D0`, `0x605290`, `0x8D4620`, `0x8C4F20`, `0x897270`, call `0x505883`, `0x5058A0`, `0x60546C`, `0x605677`, `0x60584C`, `0x60606F`
[Any-aspect composition](../src/game/titles/ff13/rendering/composition_aspect.cpp)|call `0xA9884F`, `0xA49FB6`, `0x4FC3D9`
[Any-aspect backdrops](../src/game/titles/ff13/ui/backdrop/backdrop_capture.cpp)|call `0x5B5F96`, `0x5B647B`, `0x63FD59`, `0x6401E5`, `0x640969`, `0x6410D0`, `0x6401C3`, `0x6406D9`, `0x640DA3`, `0x64152E`
[Any-aspect movies](../src/game/titles/ff13/rendering/movie_aspect.cpp)|detour `0xC08CF0`, call `0xC09168`
[Minimap alert VFX](../src/game/titles/ff13/ui/map_alert_vfx.cpp)|call `0x602E98`
[Any-aspect menus](../src/game/titles/ff13/ui/menu/menu_aspect.cpp)|detour `0x5B5720`, `0x55ACA0`, `0x5662F0`, `0x572AB0`, `0x649DE0`, `0x64EA40`, `0x6509E0`, `0x653AC0`, `0x544150`, `0x6637D0`, `0x5BDA80`, `0x565690`; call `0x4D86E3`, `0x668EBB`, `0x668F11`, `0x5BDAE8`; patch `0x4EB0BB` (6B)

## XIII-2

Feature|Modified RVAs
-|-
[Frame pacing](../src/game/titles/ff13_2/timing/frame_pacing_runtime.cpp)|detour `0x802610`, `0x6204D0`, `0x4DEAC0`, `0x4FE9D0`, `0x152360`, `0x1DA090`; call `0x8043C2`, `0x804400`, `0x804E8A`, `0x8050EA`, `0x804E7A`, `0x8050DA`; patch `0x8027DA` (2B)
[Pipelined GPU sync](../src/game/titles/ff13_2/rendering/gpu_sync_opt.cpp)|detour `0x81CCA0`, patch `0x8027C2` (5B)
[Stream binding & draw opt](../src/game/titles/ff13_2/rendering/stream_binding_opt.cpp)|detour `0x81D710`, `0x81D890`, `0x6B0680`, `0x8626F0`, `0x8615B0`, `0x830AF0`, `0x830B50`, `0x8310E0`, `0x832B20`
[SIMD math & depth sort](../src/game/titles/ff13_2/rendering/simd_math_opt.cpp)|detour `0x66CD20`, `0x87A50`, `0x682780`, `0x12D240`, `0x37FE0`, `0x8B8B70`, `0x66B650`, `0xB6DB0`, `0x125F90`, `0x85E980`
[Resource budget](../src/game/titles/ff13_2/resources/budget.cpp)|detour `0x35550`, `0x282B90`; call `0x2827FB`, `0x282900`, `0x934E5`
[Resource loader opt](../src/game/titles/ff13_2/resources/loader_opt.cpp)|detour `0x2ABCD0`; call `0x2AB948`, `0x2F108`, `0x2ABFDF`, `0x2AC1CF`, `0x28DDB`, `0x8350A0`, `0x834F67`, `0x834FD4`
[Resource unwrap](../src/game/titles/ff13_2/resources/unwrap.cpp)|detour `0x82FA30`
[Fixed-depth shadows](../src/game/titles/ff13_2/rendering/shadows/fixed_depth.cpp)|detour `0x8442F0`, `0x8215B0`, `0x8219E0`
[Direct shadow atlas](../src/game/titles/ff13_2/rendering/shadows/direct_atlas.cpp)|detour `0x34BE60`, `0x6418E0`, `0x821330`, `0x8447F0`
[Root motion](../src/game/titles/ff13_2/animation/root_motion.cpp)|detour `0x7F1800`
[Chain timing](../src/game/titles/ff13_2/animation/chain_timing.cpp)|detour `0x78B370`
[Chocobo race camera](../src/game/titles/ff13_2/camera/chocobo_race.cpp)|detour `0x2C1AF0`, `0x53F540`, `0x53F6A0`
[Scene A Bahamut camera](../src/game/titles/ff13_2/camera/scene_a_bahamut.cpp)|call `0x129C4E`
[Cutscene terminal frames](../src/game/titles/ff13_2/timing/cutscene_terminal_frame.cpp)|detour `0x8C7C10`, `0x8B02F0`, `0x8ADFA0`, `0x8AD460`, `0x8B0220`, `0x551320`, `0x551F00`, `0x550180`, `0x8C6E40`
[Prompt mode & layout](../src/game/titles/ff13_2/ui/prompt_mode_manager.cpp)|detour `0x3A19B0`, `0x2A5D00`, `0x4F7160`, `0x4EA600`, `0x492880`, write `0x4D4E2B8`
[QTE prompts](../src/game/titles/ff13_2/ui/qte/qte_prompt_lifecycle.cpp)|detour `0x3B22B0`, `0x3B23F0`, `0x3AC750`, `0x3B5030`
[High-res HUD sampling](../src/game/titles/ff13_2/rendering/hud_sampling.cpp)|patch `0x4E013B`, `0x4E0140` (1B)
[Add-on notification](../src/game/titles/ff13_2/ui/addon_notification.cpp)|detour `0x492840`, `0x1DB80`, `0x483660`
[Graceful shutdown](../src/game/shared/graceful_shutdown.cpp)|detour `0x8046B0`
[Language override](../src/game/shared/language_override.cpp)|IAT `kernel32!Sleep`, write `0x1F46D98`, `0x1F46D9C`, `0x4D6B365`
[Camera aspect, FOV & res](../src/game/titles/ff13_2/camera/aspect_ratio.cpp)|detour `0x1996A0`, `0x26B970`, `0x269CD0`, `0x269B60`, `0x6E8C20`; 2B patches `0x82F9AA`, `0x82F9CD`, `0x82F9DB`, `0x82FAEC`, `0x82FF28`, `0x82FF37`, `0x8328DC`, `0x8328E8`, `0x8329BC`, `0x8329C8`, `0x832EAC`, `0x832EB8`
[Any-aspect GUI & minimap](../src/game/titles/ff13_2/ui/gui_aspect.cpp)|detour `0x39E570`, `0x809720`, `0x81AD60`, `0x490AB0`; call `0x490B4D`, `0x490C69`, `0x490D1D`
[Any-aspect movies](../src/game/titles/ff13_2/rendering/movie_aspect.cpp)|detour `0x61F0C0`, call `0x8250D9`, patch `0x809FDB` (3B)
[Any-aspect UI & menus](../src/game/titles/ff13_2/ui/main_menu_frame.cpp)|detour `0x6CC5E0`, `0x6A1CC0`, `0x492770`, `0x377AD0`, `0x3DD9D0`, `0x4424C0`, `0x4D3E90`, `0x4387F0`, `0x49C5C0`, `0x3F0A20`, `0x49B070`, `0x41A3A0`, call `0x4897FE`

### Steam / `sgw.dll`

[`steam_cloud_safety.cpp`](../src/game/steam/steam_cloud_safety.cpp) replaces `steam_api` imports (`SteamRemoteStorage`, `SteamAPI_Shutdown`, `SteamAPI_RegisterCallback`, `SteamAPI_UnregisterCallback`, `SteamAPI_RunCallbacks`) and hooks achievement bridge vtable slot 1 (`ISteamUserStats` slots 6, 7, 10). Saves write to `%LOCALAPPDATA%` first and mirror synchronously on the main thread to `ISteamRemoteStorage`, with startup timestamp/size reconciliation.

## LR

Feature|Modified RVAs
-|-
[Field of view](../src/game/titles/lightning_returns/camera/fov.cpp)|detour `0x30A070`, `0x309EF0`
[Frame pacing](../src/game/titles/lightning_returns/timing/frame_pacing_runtime.cpp)|detour `0x6C33B0` (skipped if already hooked), patch `0x3443B9` (6B), write `0x4D15560`, `0x4D15570` (standalone only)
[Render optimization](../src/game/titles/lightning_returns/rendering/render_opt.cpp)|detour `0x665620`, `0x65FBF0`, `0x65FCB0`
[SIMD math](../src/game/titles/lightning_returns/rendering/simd_math_opt.cpp)|detour `0x8210`, `0xACB0`, `0xBB0B0`
[Resource loader opt](../src/game/titles/lightning_returns/resources/loader_opt.cpp)|detour `0x34B240`; call `0x34ADC2`, `0xB3880`, `0xACEFB`, `0x34B70A`, `0x34B8ED`
[Prompt mode](../src/game/titles/lightning_returns/ui/prompt_mode_manager.cpp)|detour `0x5243A0`, `0x86AD0`, IAT `xinput1_3` ordinal 2
[Prompt guides](../src/game/titles/lightning_returns/ui/button_guides/registry.cpp)|detour `0x4B4B60`, `0x484920`, `0x3C9C0`, `0x486C0`; call `0x8DD96`, `0x48BE1`, `0x48C9B`
[Add-on notification](../src/game/titles/lightning_returns/ui/addon_notification.cpp)|detour `0x4B6690`, `0x43E560`
[Schemata naming](../src/game/titles/lightning_returns/naming/schemata_name.cpp)|detour `0x470C00`
[White Chocobo naming](../src/game/titles/lightning_returns/naming/chocobo_name.cpp)|detour `0x5DA4C0`, `0x5DAD20`, `0x5DB940`
[Map marker naming](../src/game/titles/lightning_returns/naming/map_marker_name.cpp)|detour `0x43DA30`, call `0x43B81E`
[Native OSK](../src/game/titles/lightning_returns/ui/text_editor/editor.cpp)|call `0x3527F2`, `0x3528B2`, `0x3528D3`, `0x3529A9`
[Snapshot availability](../src/game/titles/lightning_returns/snapshot/mode_controller.cpp)|call `0x338D9D`, `0x3B0877`, `0x3F40B0`, `0x3F4333`, `0x3F4460`, `0x3F4508`, `0x1BB174`
[Snapshot Outerworld menu](../src/game/titles/lightning_returns/snapshot/outerworld_menu.cpp)|detour `0x50480`, `0x52F10`, `0x3BAD50`; call `0x587EB`, `0x587C1`, `0x4F746`
[Snapshot capture](../src/game/titles/lightning_returns/snapshot/capture_pipeline.cpp)|detour `0x47EC0`, `0x47E30`, `0x48030`
[Language override](../src/game/shared/language_override.cpp)|IAT `winmm!timeGetTime`, write `0x1EB12EC`

VSync uses D3D presentation parameters, frame limiting runs on `Present`, and the Add-ons window menu subclasses the game window via `SetWindowSubclass`.
