# WoW DX12 Buffer Allocator

`WoWDx12Buffers.asi` addresses [DX12 camera-turn stutter in WoW Forever](https://github.com/ClassicWoWCommunity/forever-bugs/issues/706). When WoW creates many small buffers at once, asking the driver for a separate allocation for each one can stall a frame. The plug-in places up to 16 buffers in each 1 MiB heap. The [original measurements](https://github.com/ClassicWoWCommunity/forever-bugs/issues/706#issuecomment-8243833785) cover an earlier build on a Radeon RX 6900 XT.

**WoW is an online game with anti-cheat.** Check the game's rules before loading third-party code. Injecting or loading an ASI is at your own risk.

## Build and load

1. Use an OptiScaler build with plug-in API v4 and the D3D12 resource callbacks. The normal OptiScaler package does not include this ASI.
2. From an x64 Visual Studio Developer Command Prompt with the C++ tools and Windows SDK installed, run `build.cmd` in this directory.
3. Copy only `bin\Release\WoWDx12Buffers.asi` into OptiScaler's `[Plugins] Path`. Set `LoadAsiPlugins=true` under `[Plugins]`. No profile or plug-in INI is needed.
4. Start `Wow.exe` with native DirectX 12 and Neural Rendering off. Use no frame generation or the built-in FSR FG with Upscaler input. The latter can be paused. Anti-Lag 2 and a frame cap do not disable the allocator.
5. Look for `coverage=0x7F`, `state=armed` and a rising `placed` count in `%TEMP%\WoWDx12Buffers-<PID>.log`. The first eligible request uses the game's original allocation. A missing API or rejected registration is reported in OptiScaler's log.

To turn it off, close the game and remove the ASI or add `WoWDx12Buffers.asi` to `[Plugins] DisabledAsi` before restarting.

## Scope

There is no game version, GPU model or vendor list. The plug-in accepts only direct requests from the main `Wow.exe` image on the presenting D3D12 device. It checks the device interfaces, local memory budget and resource properties at runtime. Other executables decline registration. A swap-chain change on the same device does not retire the allocator. When the device changes, new requests use the original path until the previous device's tracked heaps, resources and calls have drained and the new device passes its checks.

Eligible buffers are strictly larger than 16 KiB and smaller than 64 KiB, `DEFAULT`, `COMMON`, row-major, with no resource flags and exactly `CREATE_NOT_ZEROED` on the heap. Each buffer gets a new 64 KiB region. A single surviving buffer keeps the full heap alive. `blocks_live`, `blocks_peak` and `resources_live` show that cost. Under memory pressure or contention the original allocation runs instead.

Placed buffers share heap residency. Individual eviction, residency, priority or sharing requests on a replacement stop further substitutions. The original call still runs on that buffer and can fail. The plug-in returns the real result and cannot convert previously delivered buffers back to committed allocations. A heap property query alone does not stop substitutions if the reported properties match.

## Live region check

After `build.cmd`, run these commands from the same prompt:

```cmd
cl /nologo /std:c++20 /EHsc /O2 /MD /W4 /WX tests\live_regions.cpp d3d12.lib dxgi.lib /Foobj\Release\ /Fe:bin\Release\live_regions.exe
bin\Release\live_regions.exe
```

CI passes `--warp` to use the Windows software adapter. An unavailable allocator contract fails the check. It verifies the SDK boundary, address ranges, interleaved release and heap destruction. It does not exercise the game or its swap chains.
