#!/usr/bin/env python3
"""Generates runtime/host/gles/gles_proto.h (opcodes & wire constants for GLES 3.0 forwarding).

Usage:
    python3 runtime/tools/gen_gles.py

See runtime/refactor/42-gles.md sections 4.3-4.4.
"""

from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "host" / "gles" / "gles_proto.h"

# (name, opcode, roundtrip, notes)
OPCODES = [
    ("SET_REPLY_BLOB", 1, False, "u32 res_id: bind guest-backed blob for synchronous replies"),
    ("GET_STRING", 2, True, "u32 name -> reply: u32 len + bytes (NUL-terminated)"),
    ("GET_ERROR", 3, True, "-> reply: u32 err"),
    ("GET_INTEGERV", 4, True, "u32 pname, u32 max_count -> reply: u32 count + i32[count]"),
    ("FLUSH", 5, False, ""),
    ("FINISH", 6, True, "-> reply: u32 ok"),
    ("VIEWPORT", 7, False, "i32 x, i32 y, i32 w, i32 h"),
    ("SCISSOR", 8, False, "i32 x, i32 y, i32 w, i32 h"),
    ("ENABLE", 9, False, "u32 cap"),
    ("DISABLE", 10, False, "u32 cap"),
    ("CLEAR_COLOR", 11, False, "f32 r, f32 g, f32 b, f32 a"),
    ("CLEAR_DEPTHF", 12, False, "f32 d"),
    ("CLEAR_STENCIL", 13, False, "i32 s"),
    ("CLEAR", 14, False, "u32 mask"),
    ("BLEND_FUNC", 15, False, "u32 sfactor, u32 dfactor"),
    ("DEPTH_FUNC", 16, False, "u32 func"),
    ("CULL_FACE", 17, False, "u32 mode"),
    ("GEN_RENDERBUFFERS", 20, False, "u32 count + u32 guest_ids[count]"),
    ("DELETE_RENDERBUFFERS", 21, False, "u32 count + u32 guest_ids[count]"),
    ("BIND_RENDERBUFFER", 22, False, "u32 target, u32 guest_id"),
    ("RENDERBUFFER_STORAGE", 23, False, "u32 target, u32 format, i32 w, i32 h"),
    ("GEN_FRAMEBUFFERS", 24, False, "u32 count + u32 guest_ids[count]"),
    ("DELETE_FRAMEBUFFERS", 25, False, "u32 count + u32 guest_ids[count]"),
    ("BIND_FRAMEBUFFER", 26, False, "u32 target, u32 guest_id"),
    ("FRAMEBUFFER_RENDERBUFFER", 27, False, "u32 target, u32 attachment, u32 rbtarget, u32 rb_guest_id"),
    ("FRAMEBUFFER_TEXTURE_2D", 28, False, "u32 target, u32 attachment, u32 textarget, u32 tex_guest_id, i32 level"),
    ("CHECK_FRAMEBUFFER_STATUS", 29, True, "u32 target -> reply: u32 status"),
    ("CREATE_SHADER", 30, False, "u32 type, u32 guest_id"),
    ("DELETE_SHADER", 31, False, "u32 guest_id"),
    ("SHADER_SOURCE", 32, False, "u32 guest_id, u32 src_len + bytes"),
    ("COMPILE_SHADER", 33, False, "u32 guest_id"),
    ("GET_SHADERIV", 34, True, "u32 guest_id, u32 pname -> reply: i32 val"),
    ("GET_SHADER_INFO_LOG", 35, True, "u32 guest_id, u32 max_len -> reply: u32 len + bytes"),
    ("CREATE_PROGRAM", 36, False, "u32 guest_id"),
    ("DELETE_PROGRAM", 37, False, "u32 guest_id"),
    ("ATTACH_SHADER", 38, False, "u32 prog_guest_id, u32 shader_guest_id"),
    ("DETACH_SHADER", 39, False, "u32 prog_guest_id, u32 shader_guest_id"),
    ("LINK_PROGRAM", 40, False, "u32 prog_guest_id"),
    ("GET_PROGRAMIV", 41, True, "u32 prog_guest_id, u32 pname -> reply: i32 val"),
    ("GET_PROGRAM_INFO_LOG", 42, True, "u32 prog_guest_id, u32 max_len -> reply: u32 len + bytes"),
    ("USE_PROGRAM", 43, False, "u32 prog_guest_id"),
    ("GET_UNIFORM_LOCATION", 44, True, "u32 prog_guest_id, u32 name_len + bytes -> reply: i32 loc"),
    ("GET_ATTRIB_LOCATION", 45, True, "u32 prog_guest_id, u32 name_len + bytes -> reply: i32 loc"),
    ("UNIFORM1I", 46, False, "i32 loc, i32 v0"),
    ("UNIFORM1F", 47, False, "i32 loc, f32 v0"),
    ("UNIFORM2F", 48, False, "i32 loc, f32 v0, f32 v1"),
    ("UNIFORM3F", 49, False, "i32 loc, f32 v0, f32 v1, f32 v2"),
    ("UNIFORM4F", 50, False, "i32 loc, f32 v0, f32 v1, f32 v2, f32 v3"),
    ("UNIFORM_MATRIX4FV", 51, False, "i32 loc, i32 count, u32 transpose, f32[16*count]"),
    ("GEN_BUFFERS", 52, False, "u32 count + u32 guest_ids[count]"),
    ("DELETE_BUFFERS", 53, False, "u32 count + u32 guest_ids[count]"),
    ("BIND_BUFFER", 54, False, "u32 target, u32 guest_id"),
    ("BUFFER_DATA", 55, False, "u32 target, u32 size, u32 usage, u32 has_data + bytes"),
    ("BUFFER_SUB_DATA", 56, False, "u32 target, u32 offset, u32 size + bytes"),
    ("GEN_VERTEX_ARRAYS", 57, False, "u32 count + u32 guest_ids[count]"),
    ("DELETE_VERTEX_ARRAYS", 58, False, "u32 count + u32 guest_ids[count]"),
    ("BIND_VERTEX_ARRAY", 59, False, "u32 guest_id"),
    ("ENABLE_VERTEX_ATTRIB_ARRAY", 60, False, "u32 index"),
    ("DISABLE_VERTEX_ATTRIB_ARRAY", 61, False, "u32 index"),
    ("VERTEX_ATTRIB_POINTER", 62, False, "u32 index, i32 size, u32 type, u32 normalized, i32 stride, u64 offset"),
    ("GEN_TEXTURES", 63, False, "u32 count + u32 guest_ids[count]"),
    ("DELETE_TEXTURES", 64, False, "u32 count + u32 guest_ids[count]"),
    ("BIND_TEXTURE", 65, False, "u32 target, u32 guest_id"),
    ("ACTIVE_TEXTURE", 66, False, "u32 texture"),
    ("TEX_PARAMETERI", 67, False, "u32 target, u32 pname, i32 param"),
    ("TEX_IMAGE_2D", 68, False, "u32 target, i32 level, i32 internalfmt, i32 w, i32 h, i32 border, u32 fmt, u32 type, u32 data_len + bytes"),
    ("TEX_SUB_IMAGE_2D", 69, False, "u32 target, i32 level, i32 x, i32 y, i32 w, i32 h, u32 fmt, u32 type, u32 data_len + bytes"),
    ("DRAW_ARRAYS", 70, False, "u32 mode, i32 first, i32 count"),
    ("DRAW_ELEMENTS", 71, False, "u32 mode, i32 count, u32 type, u64 offset"),
    ("READ_PIXELS", 72, True, "i32 x, i32 y, i32 w, i32 h, u32 fmt, u32 type, u32 max_bytes -> reply: u32 len + bytes"),
    ("EXPORT_RENDERBUFFER", 73, False, "u32 rb_guest_id, u32 gpu_res_id: bind renderbuffer texture to virtio-gpu resource for zero-copy dmabuf"),
]


def main() -> None:
    lines = [
        "#ifndef ELF_RUNTIME_HOST_GLES_GLES_PROTO_H",
        "#define ELF_RUNTIME_HOST_GLES_GLES_PROTO_H",
        "",
        "// Generated by runtime/tools/gen_gles.py — DO NOT EDIT BY HAND.",
        "// Wire protocol for GLES 3.0 API forwarding over virtio-gpu EXECBUFFER (refactor/42-gles.md).",
        "// Each command is 4-byte aligned, little-endian: [u32 opcode][u32 total_bytes][payload...].",
        "",
        "#include <stdint.h>",
        "",
        "enum {",
        "    GLES_PROTO_VERSION = 1,",
        "    GLES_CAPSET_ID = 25, // matches HOST_GPU_CAPSET_GLES in core/host_gpu.h",
        "    GLES_CMD_HEADER_BYTES = 8,",
        "};",
        "",
        "typedef enum GlesOpcode {",
    ]
    for name, code, rt, notes in OPCODES:
        tag = " [roundtrip]" if rt else ""
        comment = f" // {notes}{tag}" if (notes or tag) else ""
        lines.append(f"    GLES_OP_{name} = {code},{comment}")
    lines += [
        "} GlesOpcode;",
        "",
        "#endif",
        "",
    ]
    OUT.parent.mkdir(parents=True, exist_ok=True)
    OUT.write_text("\n".join(lines), encoding="utf-8")
    print(f"wrote {OUT} ({len(OPCODES)} opcodes)")


if __name__ == "__main__":
    main()
