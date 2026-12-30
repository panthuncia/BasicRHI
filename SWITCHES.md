# Switches

BasicRHI reads these environment variables, most of them once, when what they change is first used. A host that sets one for
its own process does it before it creates a device. None is needed in normal use: they are for diagnosis, measurement and tests.

| Switch | Values |
| --- | --- |
| `BASICRHI_BARRIER_PROBE` | `<label part>`, Vulkan, with the command census on: each image barrier of the lists whose census label holds that text ("*": every list) is recorded alone and timed, to find what a barrier costs |
| `BASICRHI_BARRIER_PROBE_FILE` | `<file>`, with BASICRHI_BARRIER_PROBE: the mean cost per image barrier goes there every 300 presents |
| `BASICRHI_COMMAND_POOL_PROBE` | `<n>`, Vulkan: at the first command pool, n more are made and kept, each with one recorded empty buffer, so the kernel VRAM counter's difference against a run without it is the driver's command memory per pool |
| `BASICRHI_COMMAND_POOL_PROBE_SHARED` | 1, with BASICRHI_COMMAND_POOL_PROBE: the n buffers in one shared pool instead, to measure the memory per buffer |
| `BASICRHI_COMMAND_POOL_SITES` | 1, Vulkan: each live command pool's creating call stack, logged with the driver objects line by call site |
| `BASICRHI_D3D12_RESET_TRACE` | 1, D3D12: keeps the stack of each command list's last reset, and logs it with the warning for a list reset while it records |
| `BASICRHI_DEVICE_MEMORY_REPORT` | Vulkan: 0 makes the device without the driver's device memory report, on by default where the device has it |
| `BASICRHI_DX12_BACKGROUND_WORK` | 0, D3D12: the driver neither profiles pipelines nor recompiles them on idle CPU cores (Windows developer mode only), to tell whether a fault that needs a quiet CPU comes from that |
| `BASICRHI_DX12_FULL_BARRIERS` | 1, D3D12: every barrier waits for and blocks all work, so a missing or too narrow sync scope shows as a change in what the frame draws |
| `BASICRHI_DX12_PIPELINE_CACHE_MAX_MB` | Megabytes the D3D12 pipeline cache file may reach before a start skips reading it and rewrites it with that session's pipelines (default 512; 0: no cap) |
| `BASICRHI_DX12_SPLIT_CALLS` | D3D12: 1 begins a new ExecuteCommandLists call at each kept list that follows another list than the last time, 0 never does. Unset: on NVIDIA only, whose driver stops the queue otherwise |
| `BASICRHI_DX12_SUBMIT_LOG` | 1: each D3D12 queue's last 64 submissions in the stall report |
| `BASICRHI_DX12_TEST_NO_DEPTH` | 1, D3D12: every graphics pipeline without depth, stencil or culling, to tell a draw its depth or stencil test rejects from one that never rasterizes |
| `BASICRHI_HEAP_BIND_REPEAT` | `<n>`, Vulkan: each descriptor heap bind is recorded n more times, to measure what a bind costs on the GPU |
| `BASICRHI_KEPT_LIST_CHECK` | 1: in a D3D12 stall or lost-device report, log what the stuck submission's kept lists bake in that changed since they were recorded (resources freed or placed over, slots written again); turns on BASICRHI_DX12_SUBMIT_LOG too |
| `BASICRHI_LIST_LIFETIME` | 1: log a command list submitted again, or its allocator reset, before its last submission completed (D3D12, and hosts that ask); 2: also end the process |
| `BASICRHI_LOCAL_BUDGET_MIB` | `<MiB>`: the device-local heap acts as a card of that size: its budget reads at most that, and on Vulkan an allocation that takes the process past it fails as on a full card (D3D12: the budget only) |
| `BASICRHI_LOCAL_BUDGET_ONLY` | 1, with BASICRHI_LOCAL_BUDGET_MIB: what that refuses finds no place in system memory either, as when both are full (Vulkan) |
| `BASICRHI_MEMORY_DUMP` | `<file>`, Vulkan: each live memory report also writes every live allocation there, largest first; {n} in the path is the report's number |
| `BASICRHI_PAD_LISTS` | `<n>`, Vulkan: n empty command buffers after each list of every submission, to measure a command buffer boundary's GPU cost |
| `BASICRHI_RELEASE_COMMAND_MEMORY` | 1, Vulkan: command buffer resets hand the driver's command memory back instead of keeping it for the next recording (attribution; costs a re-allocation at every recording) |
| `BASICRHI_SPLIT_SUBMITS` | 1, Vulkan: every list of a submission in a queue submission of its own, to measure a submission's GPU cost |
| `BASICRHI_STREAMLINE_LOG` | 1: Streamline's log, verbose, in the host's log |
| `BASICRHI_UNBOUND_HEAPS_CHECK` | 1: Vulkan descriptor-buffer model: log a draw or dispatch on a list with no descriptor heaps set since it began, an ExecuteCommands or generated commands (the first 16, with the pass) |
| `BASICRHI_VK_ACCELERATION_STRUCTURE_ADDRESSES` | 1: the descriptor-buffer model gives shaders each acceleration structure's address instead of its descriptor, as it does by itself where the driver allows none in the heap (AMD) |
| `BASICRHI_VK_BINARY_KEY_DUMP` | `<file>`: each pipeline binary lookup appends whether the store had it and a hash of each part of the key; diff two runs' files to find the part that changed |
| `BASICRHI_VK_BINDING` | buffer\|heap: native Vulkan's binding model, instead of the device's best (descriptor heap where it has it, else descriptor buffer) |
| `BASICRHI_VK_CRASH_MARKERS` | 1: BasicRHI's native crash markers and fault reports (whichever of VK_AMD_buffer_marker, VK_NV_device_diagnostic_checkpoints and VK_EXT_device_fault the device has), also on the device adopted from DXVK |
| `BASICRHI_VK_CRASH_MARKER_DRAWS` | 1, with crash markers on: a native marker per draw, named by its arguments, so a device lost inside one pipeline's draws names the draw |
| `BASICRHI_VK_DUMP_ISA` | `<dir>`: each Vulkan pipeline's executable statistics and ISA, where the driver gives them (VK_KHR_pipeline_executable_properties), written there |
| `BASICRHI_VK_DUMP_LOWERED` | `<dir>`: each shader module the binding model lowers, written there, so a GPU fault's shader hash can be matched to its shader |
| `BASICRHI_VK_FRAGMENT_HEAP_STORAGE_USE` | 1\|0: forces on or off the dead storage buffer read the lowering gives fragment modules on AMD's proprietary driver, whose pipeline creation fails without it |
| `BASICRHI_VK_KEEP_PIPELINES` | 1: a destroyed pipeline's VkPipeline is kept until the process ends, to tell whether a GPU fault comes from memory the driver frees with it; memory grows as pipelines are replaced |
| `BASICRHI_VK_LATE_ACQUIRE` | 0, Vulkan: without v-sync the next swap chain image is acquired right after a present, when the display can still hold them all, not just before a frame is copied into it |
| `BASICRHI_VK_LIMITS` | base: every device limit the binding model evaluation reads is clamped to the Vulkan base-spec minimum, to try a smaller device's capacities |
| `BASICRHI_VK_MAX_DESCRIPTORS` | `<n>`: every device descriptor count is clamped to n, to try a smaller device's capacities |
| `BASICRHI_VK_MODULE_IDENTIFIERS` | 0: no module identifier store; where the pipeline binary store is off, every run lowers its pipelines' modules again |
| `BASICRHI_VK_PIPELINE_BINARY` | 0: no pipeline binary store; the lowered binding models lower and compile every pipeline each run, through the pipeline cache. 1: the store on NVIDIA, where it is off by default (2 MiB of process memory per pipeline) |
| `BASICRHI_VK_PIPELINE_CACHE_MAX_MB` | Megabytes the Vulkan pipeline cache file may reach before a start skips reading it and rewrites it with that session's pipelines (default 1024; 0: no cap) |
| `BASICRHI_VK_PIPELINE_ROBUSTNESS` | core (default): pipelines get core robustBufferAccess for buffers and none for images, as native Vulkan; off: none; device: the device's robustness |
| `BASICRHI_VK_SPARE_COPY_QUEUE` | 1: native Vulkan keeps the transfer family's queue 0 for the host's uploader and folds its other copies into the graphics queue on any device, as it does where that family has one queue (the RX 9070 XT) |
| `BASICRHI_VK_VALIDATE_LOWERING` | 1: each lowered shader module is checked by the SPIR-V validator before the driver gets it |
| `BASICRHI_VK_VIEW_REF_POISON` | 1: a released buffer view ref pair covers an unbound address range that names it, so a stale ref faults there and the fault report names the pair |
| `DXVK_PIPELINE_STATS` | 1, Vulkan: logs each graphics pipeline's driver statistics (registers, spills); a name shared with DXVK |
| `SARP_D3D12_DRED` | 0\|1: D3D12's DRED off or on, over the default (on with the debug layer or crash markers) |
| `SARP_D3D12_GPU_VALIDATION` | 1, with the D3D12 debug layer: GPU-based validation too |

## Memory write validation

Builds with `BASICRHI_ENABLE_MEMCHECK` read these through the lookup the host gives (`memcheck/rhi_memcheck_config.h`).

| Switch | Values |
| --- | --- |
| `ORG_MEMCHECK` | Native Vulkan, builds with BASICRHI_ENABLE_MEMCHECK: memory write validation. guards: pads after every allocation, checked once per frame, and each list's copies, clears and attachments checked against its passes; content: also, while armed, one GPU operation at a time and every device-local buffer hashed after each list |
| `ORG_MEMCHECK_DIR` | `<dir>`: where memcheck writes findings.jsonl and summary.json; unset, the host's folder |
| `ORG_MEMCHECK_EXCLUDE` | Comma-separated resource name globs ('*', '?') that memcheck's content checks skip |
| `ORG_MEMCHECK_FRAMES` | `<from>-<to>`: memcheck's content checks run for those presents, counted from the first; the host can arm them too |
| `ORG_MEMCHECK_GUARD` | Bytes of pad memcheck keeps after every allocation in the allocator's blocks, rounded up to 256 (0: no pads) |
| `ORG_MEMCHECK_RESOURCES` | Comma-separated resource name globs: memcheck's content checks look at these buffers only |
| `ORG_MEMCHECK_SELFTEST` | true: memcheck submits one pass that declares bytes 0-4096 of its own buffer and also writes bytes 8192-12288, and logs what it finds as "[MEMCHECK] self-test found:" lines, not errors |
| `ORG_MEMCHECK_STOP` | collect: memcheck logs findings and keeps going; first: the first error ends the process; break: as first, after breaking into an attached debugger |
| `ORG_MEMCHECK_STRICT` | true: writes by command lists that declare nothing are memcheck errors, not warnings |
