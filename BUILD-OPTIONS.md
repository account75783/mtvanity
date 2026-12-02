# Build options

mtvanity V1.3, source revision 8.

mtvanity takes its settings when it is built, not when it runs. Add `-DNAME` or `-DNAME=VALUE` to the `gcc` or `clang` line. The program reads no setting from the environment. A value that cannot work stops the build with a message.

```
gcc -O3 -pthread -DMTV_CUDA -DCUDA_BPS=3 mtvanity.c -o mtvanity -lm -ldl
```

## The program (`mtvanity.c`)

| Option | Default | What it does |
|---|---|---|
| `ALLOW_INVALID_KEYGEN=Y` | `N` | Also makes keys for the reserved node IDs, `!00000000` to `!00000009` and `!ffffffff`. Such a build says so in its first line. See "Keys for reserved node IDs" in the [README](README.md). |
| `MTV_CUDA` | off | Builds the NVIDIA GPU backend. Needs `mtvanity_cuda.h` next to `mtvanity.c`, and `-ldl` on Linux. |
| `MTV_PORTABLE_ONLY` | off | Leaves out the x86 kernels, for comparison. |
| `MTV_TEST_SEARCH_S=N` | `60` | Seconds a search inside the self-test may take before it counts as failed. Raise it only where the program runs very slowly, such as under an emulator. |

## The GPU backend (`mtvanity_cuda.h`, with `-DMTV_CUDA`)

| Option | Default | What it does |
|---|---|---|
| `CUDA_EXACT=0` | `1` | `1`: the GPU checks a key against the whole pattern before it reports it. `0`: the V1.2 kernel, byte for byte. Use `0` only if the new kernel gives trouble on your GPU. It can miss keys when a filter is loose, and warns when that happens. |
| `CUDA_KEY_BITS=N` | `10` | A target with a node ID and a public-key pattern is filtered on its key part, with the CRC-32 skipped, only while the key parts of all such targets together let through at most one key in 2^N. Otherwise each gets the tighter of its two filters, as a rule the node ID. `0`: always the key part. An estimate, not measured on a GPU. |
| `CUDA_CAP=N` | `1024` | Keys one launch can report. |
| `CUDA_BPS=N` | `2` | Blocks per GPU multiprocessor. |
| `CUDA_W=N` | `2048` | Table points per window. A window is 2N+1 keys. |
| `CUDA_CH=N` | `16` | Table points per checkpoint. Must divide `CUDA_W`. |
| `CUDA_NT=N` | `256` | GPU threads per block. Must divide 1536. |
| `CUDA_LAUNCH_S=X` | `0.050` | Seconds one launch may take. |
| `CUDA_MAXNREG=N` | `0` | Register limit for the kernel. `0` leaves it to the driver. |
| `CUDA_PARK_MIN=X` | `1.5` | The CPU threads stop only for a GPU this many times as fast as they are. |
| `CUDA_START_S=X` | `1.0` | The driver is started only for a search that should last this many seconds on the CPU. |
| `CUDA_START_FREE=N` | `2` on Linux, `0` on Windows | CPUs left free while the driver starts. |
| `CUDA_START_KEYS=X` | 2^30 | CPUs are left free only in a search expected to need this many keys. |
| `MTV_CUDA_LIB='"name"'` | `libcuda.so.1`, `nvcuda.dll` | The driver library to load. |
| `MTV_CUDA_TIMING` | off | Prints how long each part of the GPU's start-up took. |
| `MTV_CUDA_FAULTS` | off | Adds `--cuda-fault N` and `--cuda-fail-at N`, which break the kernel or lose the GPU on purpose. For testing the tests only. |
| `CUDA_FAST=1` | `0` | An experiment on the V1.2 kernel; needs `CUDA_EXACT=0`. Measured, no gain. |

- **Only the defaults have run on a real GPU,** and of those `CUDA_EXACT=1` not yet (see [CUDA.md](CUDA.md)). `CUDA_BPS`, `CUDA_CH` and `CUDA_LAUNCH_S` were tried on one throttled laptop and none beat the noise.
- **Which GPU is chosen when the program runs:** `--gpu N`.
- **`./mtvanity --version` names the build.** `ALLOW_INVALID_KEYGEN=Y` and `CUDA_EXACT=0` show there, and in the first line of every search.
