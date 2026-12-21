"""Load an ahead-of-time native translator for PC verification and shaderc comparison.

No compiler or subprocess is invoked here. The console calls translate.h directly, without this Python adapter.
Usage: Translator(Path('build/sm86-translator/libsm86.so')).translate(code, control, stage, constants=b'').
"""

import ctypes
from pathlib import Path


class NativeError(Exception):
    pass


class Input(ctypes.Structure):
    _fields_ = [
        ("code", ctypes.c_void_p),
        ("code_size", ctypes.c_size_t),
        ("control", ctypes.c_void_p),
        ("control_size", ctypes.c_size_t),
        ("constants", ctypes.c_void_p),
        ("constants_size", ctypes.c_size_t),
        ("primitive_header", ctypes.c_void_p),
        ("primitive_header_size", ctypes.c_size_t),
        ("stage", ctypes.c_char_p),
        ("flags", ctypes.c_uint),
    ]


class Output(ctypes.Structure):
    _fields_ = [
        ("glsl", ctypes.c_void_p),
        ("reflection", ctypes.c_void_p),
        ("compute_glsl", ctypes.c_void_p),
        ("error", ctypes.c_void_p),
        ("arena_bytes", ctypes.c_size_t),
    ]


class Translator:
    def __init__(self, path: Path):
        self.lib = ctypes.CDLL(str(path))
        self.lib.sm86_translate.argtypes = [ctypes.POINTER(Input), ctypes.POINTER(Output)]
        self.lib.sm86_translate.restype = ctypes.c_int
        self.lib.sm86_output_free.argtypes = [ctypes.POINTER(Output)]
        self.peak_arena = 0

    def translate(
        self,
        code: bytes,
        control: bytes,
        stage: str | None,
        constants: bytes = b"",
        primitive_header: bytes = b"",
        *,
        driver=False,
        specialize=False,
    ):
        import json

        inp = Input(
            ctypes.cast(code, ctypes.c_void_p),
            len(code),
            ctypes.cast(control, ctypes.c_void_p),
            len(control),
            ctypes.cast(constants, ctypes.c_void_p),
            len(constants),
            ctypes.cast(primitive_header, ctypes.c_void_p),
            len(primitive_header),
            stage.encode() if stage else None,
            int(specialize) | (2 if driver else 0),
        )
        out = Output()
        try:
            ok = self.lib.sm86_translate(ctypes.byref(inp), ctypes.byref(out))
            self.peak_arena = max(self.peak_arena, out.arena_bytes)
            if not ok:
                raise NativeError(ctypes.string_at(out.error).decode() if out.error else "native allocation failed")
            return (
                ctypes.string_at(out.glsl).decode(),
                json.loads(ctypes.string_at(out.reflection)),
                ctypes.string_at(out.compute_glsl).decode() if out.compute_glsl else None,
            )
        finally:
            self.lib.sm86_output_free(ctypes.byref(out))
