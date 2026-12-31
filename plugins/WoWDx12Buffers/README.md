# WoW DX12 Buffer Allocator

`WoWDx12Buffers.asi` is an optional plug-in for the [WoW Forever DX12 camera-turn stutter](https://github.com/ClassicWoWCommunity/forever-bugs/issues/706). It suballocates the small buffers from the profiled WoW call site instead of asking the driver for a committed allocation per buffer. The original trace and timings are in the [issue follow-up](https://github.com/ClassicWoWCommunity/forever-bugs/issues/706#issuecomment-8243833785).

## Build and load

1. Build OptiScaler from the same checkout. The ASI needs the host hooks in this change; loading it in a stock OptiScaler build won't activate it.
2. From an x64 Visual Studio Developer Command Prompt with the C++ tools and Windows SDK installed, run `build.cmd` in this directory.
3. Put `WoWDx12Buffers.asi`, `WoWDx12Buffers.profiles` and `WoWDx12Buffers.ini` from `bin\Release` together in OptiScaler's configured `[Plugins] Path`. Set `LoadAsiPlugins=true` under `[Plugins]`. Leave the ASI name unchanged and don't add `-loadlate`.
4. Start Forever with native DirectX 12. `%TEMP%\WoWDx12Buffers-<PID>.log` records profile and adapter checks, substitutions and reasons for falling back. On the profiled setup, look for `profile=matched`, `coverage=0x7F` and then `state=armed` with a rising `placed` count. No hotkey is needed.

To turn it off, close the game and remove the ASI or add `WoWDx12Buffers.asi` to `[Plugins] DisabledAsi` before restarting.

## Scope

The supplied profile identifies the exact Forever 1.60.1.71619 executable and its verified allocation call site. Unknown executable builds keep the original allocation path. The RX 6900 XT is the tested adapter. Other dedicated Radeon models are experimental (`DedicatedAMD=1`) and still have to pass the device and memory-budget checks. D3D11, Vulkan, NVIDIA, Intel and integrated graphics are outside the supported routes.

The plug-in only replaces the matching small `DEFAULT` buffers. It allocates a fresh placed resource for each request and never recycles a region inside a live heap. Placed resources share their heap's residency, so this is not a general replacement for committed allocations. A new profile needs separate validation of the client's allocation and residency behavior; matching a file version alone is not enough.
