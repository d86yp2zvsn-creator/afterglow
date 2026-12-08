"""lz4.block.decompress over LZ4_decompress_safe in A64_LZ4_DLL (lift_win.cmd builds it from lz4's own source)."""
import ctypes
import os

_dll = ctypes.CDLL(os.environ["A64_LZ4_DLL"])
_dll.LZ4_decompress_safe.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_int, ctypes.c_int]
_dll.LZ4_decompress_safe.restype = ctypes.c_int


def decompress(source, uncompressed_size=-1, return_bytearray=False):
    if uncompressed_size < 0:
        raise ValueError("lz4 stand-in: needs uncompressed_size")
    src = bytes(source)
    out = ctypes.create_string_buffer(max(1, uncompressed_size))
    n = _dll.LZ4_decompress_safe(src, out, len(src), uncompressed_size)
    if n < 0:
        raise ValueError("lz4 stand-in: corrupt block (%d)" % n)
    return bytearray(out.raw[:n]) if return_bytearray else out.raw[:n]
