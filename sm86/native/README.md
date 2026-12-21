# sm86/native

Hand-written SM86 decoder and C11 memory-to-memory GLSL translator. No NVIDIA specification,
generated encoding tables, game words or external decoder are used by the implementation. Local comparisons against
the old decoder belong under `build/`; they are tests, never inputs to the decoder or its build.

| File | Purpose |
|---|---|
| `decode.h` | Allocation-free C interface: mnemonic, class identifier and fields with raw values, slot widths and symbols |
| `decode.c` | Hand-written opcode dispatch, operand forms and modifiers |
| `decoder.py` | Thin ctypes adapter; builds the C library under `build/` with the host C compiler |

The Python frontend uses this decoder by default; `SM86_DECODER=hand` (or `translate.py --decoder hand`) makes the selection explicit. `SM86_DECODER=spec` selects the old local oracle.
The binding uses `CC` (default `cc`, GCC/Clang flags) to compile a source-addressed shared library under
`build/sm86-native/`, published atomically so parallel workers can initialize together. Compilation reads only
`decode.c` and `decode.h`. The C interface itself needs neither Python nor a compiler at run time.

The supported interface is the translator's mnemonic, class identifiers, operand/modifier fields and symbols,
including both slots of constant-bank operands and the system-register aliases used by `thread.py`. This is a
decoder of the supported forms, not an exhaustive validator of every possible SM86 word.

No third-party implementation or encoding table was copied. Tests query the existing
[nvsass-disassembler](https://github.com/reoLantern/nvsass-disassembler) oracle (28f9064, MIT) through
`sass_decode.decode`, treating its decoded words as black-box answers. `tools/shaders/hand_decode_check.py` compares
all distinct words through each program's first undecodable word, including that boundary. `glsl_hash.py` compares
GLSL and reflection end to end; both tools accept a separate shader folder for each game version.

The native translator directly links `decode.c`. Python remains the reference; the C API uses only libc,
and the folder CLI adds pthreads. No Python adapter, compiler, NVIDIA files or process creation is used at run time.

| File | Purpose |
|---|---|
| `support.h`, `support.c` | Per-call arena and strings, errors and JSON output; no shared mutable state |
| `program.h`, `program.c` | Memory-buffer program loading, trimming and compact decoded instruction fields |
| `flow.h`, `flow.c` | Structured branches and tail duplication, preserving the Python fallback decisions |
| `flow_sim.c` | Off-GPU trace simulation with the same BLAKE2b branch oracle as `flow_sim.py` |
| `stage.h`, `stage.c` | Memory-buffer dump API for independently comparing program, flow, ALU and all instruction areas |
| `build.py` | Explicit ahead-of-time host build of the native library; no compiler is launched by its API |
| `builder.h`, `builder.c` | Per-program GLSL state, ordered resources and operand/assignment formatting |
| `alu.c` | Integer, float, packing and predicate instructions, ported from `glsl/alu.py` |
| `constants.c`, `constants.h`, `emit_constants.py` | Game-free GLSL helper text and LOP3 expressions from the Python reference, emitted ahead of time |
| `memory.c` | Constant, global, shared and local memory, attribute IO and register tracking |
| `thread.c` | System registers, logical warps, task/mesh IO and exits |
| `texture.c` | Texture queries, sampling, image accesses and result packing |
| `head.c` | Declarations, sorted resource bindings, ordered reflection, and task/mesh wrappers |
| `subroutines.c` | Single-caller inlining, multi-caller return proofs and structured-body splicing |
| `analysis.c` | First-invocation-store split and integer IO hints, with the Python regex cases matched directly |
| `translate.h`, `translate.c` | Thread-safe memory-to-memory API and final program assembly; caller frees returned buffers |
| `hash.h`, `hash.c` | SHA-256 program keys, independent of system crypto libraries |
| `main.c` | Folder CLI with per-program buffers and a pthread worker queue; no compiler or Python launched |


Build explicitly on the host (never from the API):

```sh
uv run sm86/native/build.py
build/sm86-translator/sm86-translate --shaders /absolute/path/build/shaders --out /absolute/path/build/native-glsl --threads 8
uv run tools/shaders/native_check.py --stages program,flow,alu,operations,final --jobs 4
uv run tools/shaders/glsl_hash.py build/native.tsv --native
uv run tools/shaders/translate.py --native --no-validate --out build/native-spirv
```

`build.py --sanitize address,undefined --out build/sm86-translator/asan/libsm86.so` also builds a sanitizer CLI.
`--cc clang` chooses the host compiler. The default library is `build/sm86-translator/libsm86.so`; the check tools
accept `--library` or `--native-library`. `emit_constants.py` is an explicit maintenance tool over game-free Python
helper strings and the LOP3 expression algorithm. Neither building nor translating invokes it.

`translate.h` exposes `sm86_translate(const Sm86Input *, Sm86Output *)`: code, control and optional `.c1` and `.gsph` buffers
in; independently allocated, NUL-terminated GLSL, reflection JSON and optional task/mesh compute GLSL out. A NULL
stage detects SPH or defaults to compute; callers with an index use its stage. `SM86_TRANSLATE_DRIVER` includes
integer hints and `cs_table`, and separates the compute variant exactly as `tools/shaders/translate.py` does.
Without it the reflection matches `glsl.translate`, including `cs_glsl`. `SM86_TRANSLATE_SPECIALIZE` mirrors
`SM86_SPEC=1`. Call `sm86_output_free` on success or failure; input buffers can then be reused. Reusing an output
requires freeing it first. `arena_bytes` reports the peak temporary arena allocation of that call, not process RSS.
All translation state and simulation scratch belong to that call; there is no global mutable state. The fixed mesh
vertex source/key accessors return immutable static strings and need no free.

The CLI writes runtime SHA-256 keys with `.glsl`, `.res.json` and optional `.cs.glsl`, plus the fixed mesh vertex
source/reflection. It uses absolute paths without `chdir`, `fgets` rather than `getline`, and publishes files by
rename so a cache seeded with hard links is safe. It does not compile GLSL. `--no-write` measures translation only;
`--dump-stage program|alu|operations` writes independent intermediate JSON. The stage API additionally accepts raw
or validated flow graphs; `native_check.py` compares these with Python on actual translated inputs. Its
`--dump-dir DIR` writes separate Python/native JSON pairs for every selected stage.

The corpus checks cover both core and driver contracts, resources, declaration and extension ordering, register
folding, subroutines, flow fallback decisions, first-store splitting, integer hints and separate compute variants.
They compare text and JSON without running shaders. Float immediates keep the reference's bitwise GLSL forms;
the six Python `repr` limits used by F2I are literal strings. Ordered arrays mirror dictionaries, sorted snapshots
mirror flow rewrites, and original instruction PCs preserve identities through subroutine inlining. Four-seed
BLAKE2b branch choices and short-circuit evaluation preserve the flow proof's decisions. These deliberate details
are commented beside the C implementation. The port reuses this repository's MIT Python rules; no additional
third-party implementation was copied. Decoder provenance is recorded above.
