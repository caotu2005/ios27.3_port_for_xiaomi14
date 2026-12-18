#!/usr/bin/env python3
"""
Patches reims-graphics.bundle/reims-graphics (for staging inside system.img under
/system/ios/assets/gpu/reims-graphics.bundle, leaving product.img 100% untouched)
to register all iOS 27.3 Objective-C wrapper selectors needed by CoreAnimation,
CMCapture (cameracaptured / Flashlight / Camera), and AppleMetalGLRenderer:

  RgfxRenderCommandEncoder:
    - setPrimitiveRestartEnabled:              -> forwards (index=-1) to 0x042614
    - setAlphaTestReferenceValue:              -> 0x58860
    - setPointSize:                            -> 0x58938
    - setDepthCleared                          -> 0x58c84
    - setStencilCleared                        -> 0x58cdc
    - setVertexAmplificationMode:value:        -> 0x585d0
    - OpenGL-on-Metal SPI state setters (safe no-op stubs):
      setVertexDepthCompareClampMask:, setFragmentDepthCompareClampMask:,
      setCommandDataCorruptModeSPI:, setClipDistanceEnableMask:,
      setDepthStencilWriteDisabled:, setAlphaTestEnabled:, setAlphaTestFunction:,
      setLogicOperationEnabled:, setLogicOperation:, setPointSmoothEnabled:,
      setPointCoordYFlipEnabled:, setRasterizationEnabled:, setDitherEnabled:,
      setColorResolveTexture:slice:depthPlane:level:atIndex:,
      setColorResolveTexture:slice:depthPlane:level:yInvert:atIndex:

  RgfxComputeCommandEncoder:
    - compressedTextureReinterpretationFlush   -> 0x5bad8

  RgfxBlitCommandEncoder:
    - copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toTexture:destinationSlice:destinationLevel:destinationOrigin:options:
                                               -> forwards to 9-arg 0x044de0
    - generateMipmapLevel:slice:               -> safe no-op

  RgfxMetalDevice:
    - maxFramebufferStorageBits                -> returns 128
    - getShaderCacheKeys                       -> returns nil
    - setShaderDebugInfoCaching:               -> safe no-op

  RgfxTexture:
    - canGenerateMipmapLevels                  -> returns NO (uses BlitCommandEncoder)
    - generateMipmapLevel:slice:               -> safe no-op
    - usageFlags                               -> forwards to -[RgfxTexture usage] (0x100a5c)

Also adds a proper S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS section_64
(__text_ios27 at 0x169600..0x16a000) so ikernel's isa_compat plainPauth rewriter
handles paciza/retab identically on all CPUs, and updates all 156 SHA-256
CodeDirectory slots in LC_CODE_SIGNATURE.
"""

import hashlib
import os
import shutil
import struct

SRC_BUNDLE = r"D:\iosport\native\stage\fw\reims-graphics.bundle"
DST_BUNDLE = r"D:\iosport\native\stage\assets\gpu\reims-graphics.bundle"


def enc_b(pc: int, target: int) -> int:
    delta = (target - pc) >> 2
    assert -(1 << 25) <= delta < (1 << 25)
    return 0x14000000 | (delta & 0x03FFFFFF)


def enc_bl(pc: int, target: int) -> int:
    delta = (target - pc) >> 2
    assert -(1 << 25) <= delta < (1 << 25)
    return 0x94000000 | (delta & 0x03FFFFFF)


def enc_adr(pc: int, reg: int, target: int) -> int:
    delta = target - pc
    assert -(1 << 20) <= delta < (1 << 20)
    immlo = delta & 0x3
    immhi = (delta >> 2) & 0x7FFFF
    return (immlo << 29) | (0x10 << 24) | (immhi << 5) | (reg & 0x1F)


def main() -> None:
    os.makedirs(os.path.join(DST_BUNDLE, "_CodeSignature"), exist_ok=True)
    for rel in ["Info.plist", "wire-version-3", os.path.join("_CodeSignature", "CodeResources")]:
        sp = os.path.join(SRC_BUNDLE, rel)
        if os.path.exists(sp):
            shutil.copy2(sp, os.path.join(DST_BUNDLE, rel))

    src_bin = os.path.join(SRC_BUNDLE, "reims-graphics")
    buf = bytearray(open(src_bin, "rb").read())
    assert len(buf) == 2560656

    # Verify expected original instructions & zero padding up to 0x16b000
    assert struct.unpack_from("<III", buf, 0x10C8CC) == (0xA9417BFD, 0xA8C24FF4, 0xD65F0FFF)
    assert all(b == 0 for b in buf[0x169600:0x16B000])

    STUB_CLASS_ADD_METHOD = 0x111AF8
    STUB_OBJC_GET_CLASS = 0x1120C8
    STUB_SEL_REGISTER_NAME = 0x1125A8

    STR_RENDER_CLS = 0x152726   # "RgfxRenderCommandEncoder"
    STR_COMPUTE_CLS = 0x152769  # "RgfxComputeCommandEncoder"
    STR_BLIT_CLS = 0x15279C     # "RgfxBlitCommandEncoder"
    STR_DEVICE_CLS = 0x152A96   # "RgfxMetalDevice"
    STR_TEXTURE_CLS = 0x152D27  # "RgfxTexture"

    STR_TYPE_F = 0x155586       # "v20@0:8f16"
    STR_TYPE_VOID = 0x152DB1    # "v16@0:8"
    STR_TYPE_QQ = 0x155348      # "v32@0:8Q16Q24"
    STR_TYPE_B = 0x153EE7       # "v20@0:8B16"
    STR_TYPE_I = 0x139C0C       # "v20@0:8I16"
    STR_TYPE_Q = 0x139C17       # "v24@0:8Q16"
    STR_TYPE_RET_Q = 0x152DB9   # "Q16@0:8"
    STR_TYPE_RET_ID = 0x152D60  # "@16@0:8"
    STR_TYPE_RET_B = 0x152D92   # "B16@0:8"

    # 1. Place C-strings at 0x16a000..0x16ae00 (outside pure-instruction __text_ios27 0x169600..0x16a000)
    str_cursor = 0x16A000

    def add_cstr(s: str) -> int:
        nonlocal str_cursor
        addr = str_cursor
        raw = s.encode("ascii") + b"\x00"
        buf[str_cursor : str_cursor + len(raw)] = raw
        str_cursor += len(raw)
        return addr

    STR_TYPE_BLIT_COPY_OPTS = add_cstr("v96@0:8@16Q24Q32{?=QQQ}40{?=QQQ}64@88Q96Q104{?=QQQ}112Q136")
    STR_TYPE_RESOLVE5 = add_cstr("v56@0:8@16Q24Q32Q40Q48")
    STR_TYPE_RESOLVE6 = add_cstr("v60@0:8@16Q24Q32Q40B48Q52")

    all_selectors = [
        "setPrimitiveRestartEnabled:",
        "setAlphaTestReferenceValue:",
        "setPointSize:",
        "setDepthCleared",
        "setStencilCleared",
        "setVertexAmplificationMode:value:",
        "setVertexDepthCompareClampMask:",
        "setFragmentDepthCompareClampMask:",
        "setCommandDataCorruptModeSPI:",
        "setClipDistanceEnableMask:",
        "setDepthStencilWriteDisabled:",
        "setAlphaTestEnabled:",
        "setAlphaTestFunction:",
        "setLogicOperationEnabled:",
        "setLogicOperation:",
        "setPointSmoothEnabled:",
        "setPointCoordYFlipEnabled:",
        "setRasterizationEnabled:",
        "setDitherEnabled:",
        "setColorResolveTexture:slice:depthPlane:level:atIndex:",
        "setColorResolveTexture:slice:depthPlane:level:yInvert:atIndex:",
        "compressedTextureReinterpretationFlush",
        "copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toTexture:destinationSlice:destinationLevel:destinationOrigin:options:",
        "generateMipmapLevel:slice:",
        "maxFramebufferStorageBits",
        "getShaderCacheKeys",
        "setShaderDebugInfoCaching:",
        "canGenerateMipmapLevels",
        "usageFlags",
    ]
    sel_addrs = {sel: add_cstr(sel) for sel in all_selectors}
    assert str_cursor < 0x16B000

    # 2. Emit IMP trampolines at 0x169e00..0x16a000 (inside __text_ios27)
    imp_cursor = 0x169E00
    imp_addrs = {}

    def emit_u32(addr: int, word: int) -> int:
        struct.pack_into("<I", buf, addr, word)
        return addr + 4

    # Shared leaf stubs (x30 is unsigned on ObjC IMP entry before pacibsp, so plain ret is exact)
    imp_noop = imp_cursor
    imp_cursor = emit_u32(imp_cursor, 0xD65F03C0)  # ret

    imp_ret0 = imp_cursor
    imp_cursor = emit_u32(imp_cursor, 0xD2800000)  # mov x0, #0
    imp_cursor = emit_u32(imp_cursor, 0xD65F03C0)  # ret

    imp_ret128 = imp_cursor
    imp_cursor = emit_u32(imp_cursor, 0xD2801000)  # mov x0, #128
    imp_cursor = emit_u32(imp_cursor, 0xD65F03C0)  # ret

    # -[RgfxRenderCommandEncoder setPrimitiveRestartEnabled:(BOOL)enabled]
    # Forwards to -[RgfxRenderCommandEncoder setPrimitiveRestartEnabled:enabled index:(uint32_t)-1] (0x042614)
    imp_addrs["setPrimitiveRestartEnabled:"] = imp_cursor
    imp_cursor = emit_u32(imp_cursor, 0x12800003)  # mov w3, #0xffffffff
    imp_cursor = emit_u32(imp_cursor, enc_b(imp_cursor, 0x042614))

    # C++ RgfxEncoder* bridges (self->_encoder at [x0, #8])
    for sel, cpp_target in [
        ("setAlphaTestReferenceValue:", 0x58860),
        ("setPointSize:", 0x58938),
        ("setDepthCleared", 0x58C84),
        ("setStencilCleared", 0x58CDC),
        ("compressedTextureReinterpretationFlush", 0x5BAD8),
    ]:
        imp_addrs[sel] = imp_cursor
        imp_cursor = emit_u32(imp_cursor, 0xF9400400)  # ldr x0, [x0, #8]
        imp_cursor = emit_u32(imp_cursor, enc_b(imp_cursor, cpp_target))

    # 2-arg uint64 setter: (self=x0, _cmd=x1, mode=x2, value=x3) -> (this=x0->_encoder, x1=mode, x2=value)
    imp_addrs["setVertexAmplificationMode:value:"] = imp_cursor
    imp_cursor = emit_u32(imp_cursor, 0xAA0203E1)  # mov x1, x2
    imp_cursor = emit_u32(imp_cursor, 0xAA0303E2)  # mov x2, x3
    imp_cursor = emit_u32(imp_cursor, 0xF9400400)  # ldr x0, [x0, #8]
    imp_cursor = emit_u32(imp_cursor, enc_b(imp_cursor, 0x585D0))

    # 10-arg Blit copyFromTexture:...destinationOrigin:options: -> tail-branch to 9-arg 0x044de0
    blit_copy_opts_sel = (
        "copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:"
        "toTexture:destinationSlice:destinationLevel:destinationOrigin:options:"
    )
    imp_addrs[blit_copy_opts_sel] = imp_cursor
    imp_cursor = emit_u32(imp_cursor, enc_b(imp_cursor, 0x044DE0))

    # -[RgfxTexture usageFlags] -> tail-branch to -[RgfxTexture usage] (0x100a5c)
    imp_addrs["usageFlags"] = imp_cursor
    imp_cursor = emit_u32(imp_cursor, enc_b(imp_cursor, 0x100A5C))

    for sel in [
        "setVertexDepthCompareClampMask:",
        "setFragmentDepthCompareClampMask:",
        "setCommandDataCorruptModeSPI:",
        "setClipDistanceEnableMask:",
        "setDepthStencilWriteDisabled:",
        "setAlphaTestEnabled:",
        "setAlphaTestFunction:",
        "setLogicOperationEnabled:",
        "setLogicOperation:",
        "setPointSmoothEnabled:",
        "setPointCoordYFlipEnabled:",
        "setRasterizationEnabled:",
        "setDitherEnabled:",
        "setColorResolveTexture:slice:depthPlane:level:atIndex:",
        "setColorResolveTexture:slice:depthPlane:level:yInvert:atIndex:",
        "generateMipmapLevel:slice:",
        "setShaderDebugInfoCaching:",
    ]:
        imp_addrs[sel] = imp_noop

    imp_addrs["getShaderCacheKeys"] = imp_ret0
    imp_addrs["canGenerateMipmapLevels"] = imp_ret0
    imp_addrs["maxFramebufferStorageBits"] = imp_ret128

    assert imp_cursor <= 0x16A000

    # 3. Emit initializer continuation at 0x169600..0x169e00
    pc = 0x169600

    def emit_register_class(cls_str_addr: int, methods: list[tuple[str, int]]) -> None:
        nonlocal pc
        pc = emit_u32(pc, enc_adr(pc, 0, cls_str_addr))
        pc = emit_u32(pc, enc_bl(pc, STUB_OBJC_GET_CLASS))
        pc = emit_u32(pc, 0xAA0003F3)  # mov x19, x0
        skip_patch_pc = pc
        pc += 4  # placeholder cbz x19, end_of_cls
        for sel, type_str_addr in methods:
            pc = emit_u32(pc, enc_adr(pc, 0, sel_addrs[sel]))
            pc = emit_u32(pc, enc_bl(pc, STUB_SEL_REGISTER_NAME))
            pc = emit_u32(pc, 0xAA0003E1)  # mov x1, x0 (SEL)
            pc = emit_u32(pc, 0xAA1303E0)  # mov x0, x19 (Class)
            pc = emit_u32(pc, enc_adr(pc, 2, imp_addrs[sel]))
            pc = emit_u32(pc, 0xDAC123E2)  # paciza x2 (IMP function pointer)
            pc = emit_u32(pc, enc_adr(pc, 3, type_str_addr))
            pc = emit_u32(pc, enc_bl(pc, STUB_CLASS_ADD_METHOD))
        rel = (pc - skip_patch_pc) >> 2
        cbz_x19 = 0xB4000000 | ((rel & 0x7FFFF) << 5) | 19
        struct.pack_into("<I", buf, skip_patch_pc, cbz_x19)

    emit_register_class(
        STR_RENDER_CLS,
        [
            ("setPrimitiveRestartEnabled:", STR_TYPE_B),
            ("setAlphaTestReferenceValue:", STR_TYPE_F),
            ("setPointSize:", STR_TYPE_F),
            ("setDepthCleared", STR_TYPE_VOID),
            ("setStencilCleared", STR_TYPE_VOID),
            ("setVertexAmplificationMode:value:", STR_TYPE_QQ),
            ("setVertexDepthCompareClampMask:", STR_TYPE_I),
            ("setFragmentDepthCompareClampMask:", STR_TYPE_I),
            ("setCommandDataCorruptModeSPI:", STR_TYPE_Q),
            ("setClipDistanceEnableMask:", STR_TYPE_I),
            ("setDepthStencilWriteDisabled:", STR_TYPE_B),
            ("setAlphaTestEnabled:", STR_TYPE_B),
            ("setAlphaTestFunction:", STR_TYPE_Q),
            ("setLogicOperationEnabled:", STR_TYPE_B),
            ("setLogicOperation:", STR_TYPE_Q),
            ("setPointSmoothEnabled:", STR_TYPE_B),
            ("setPointCoordYFlipEnabled:", STR_TYPE_B),
            ("setRasterizationEnabled:", STR_TYPE_B),
            ("setDitherEnabled:", STR_TYPE_B),
            ("setColorResolveTexture:slice:depthPlane:level:atIndex:", STR_TYPE_RESOLVE5),
            ("setColorResolveTexture:slice:depthPlane:level:yInvert:atIndex:", STR_TYPE_RESOLVE6),
        ],
    )
    emit_register_class(
        STR_COMPUTE_CLS,
        [
            ("compressedTextureReinterpretationFlush", STR_TYPE_VOID),
        ],
    )
    emit_register_class(
        STR_BLIT_CLS,
        [
            (blit_copy_opts_sel, STR_TYPE_BLIT_COPY_OPTS),
            ("generateMipmapLevel:slice:", STR_TYPE_QQ),
        ],
    )
    emit_register_class(
        STR_DEVICE_CLS,
        [
            ("maxFramebufferStorageBits", STR_TYPE_RET_Q),
            ("getShaderCacheKeys", STR_TYPE_RET_ID),
            ("setShaderDebugInfoCaching:", STR_TYPE_B),
        ],
    )
    emit_register_class(
        STR_TEXTURE_CLS,
        [
            ("canGenerateMipmapLevels", STR_TYPE_RET_B),
            ("generateMipmapLevel:slice:", STR_TYPE_QQ),
            ("usageFlags", STR_TYPE_RET_Q),
        ],
    )

    # Restore original 0x10c80c epilogue:
    pc = emit_u32(pc, 0xA9417BFD)  # ldp x29, x30, [sp, #16]
    pc = emit_u32(pc, 0xA8C24FF4)  # ldp x20, x19, [sp], #32
    pc = emit_u32(pc, 0xD65F0FFF)  # retab
    assert pc <= 0x169E00

    # Patch 0x10c8cc to jump to 0x169600
    struct.pack_into("<I", buf, 0x10C8CC, enc_b(0x10C8CC, 0x169600))

    # 4. Add section_64 "__text_ios27" (0x169600..0x16a000, S_ATTR_PURE_INSTRUCTIONS|S_ATTR_SOME_INSTRUCTIONS)
    # to LC_SEGMENT_64(__TEXT) so ikernel's isa_compat plainPauth rewrites paciza/retab cleanly.
    magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, hflags, hres = struct.unpack_from("<8I", buf, 0)
    assert magic == 0xFEEDFACF
    seg0_cmd, seg0_sz = struct.unpack_from("<II", buf, 32)
    assert seg0_cmd == 0x19  # LC_SEGMENT_64 (__TEXT)
    nsects0 = struct.unpack_from("<I", buf, 32 + 64)[0]
    assert nsects0 == 13
    assert 32 + sizeofcmds + 80 <= 0x4000  # plenty of header padding before __text at 0x4000

    insert_at = 32 + seg0_sz
    rest_len = (32 + sizeofcmds) - insert_at
    # Shift subsequent load commands right by 80 bytes
    buf[insert_at + 80 : insert_at + 80 + rest_len] = buf[insert_at : insert_at + rest_len]

    new_sect = struct.pack(
        "<16s16sQQIIIIIIII",
        b"__text_ios27\x00\x00\x00\x00",
        b"__TEXT\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00",
        0x169600,   # addr
        0xA00,      # size (0x169600..0x16a000 pure code)
        0x169600,   # offset
        2,          # align (2^2 = 4)
        0,          # reloff
        0,          # nreloc
        0x80000400, # S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS
        0,
        0,
        0,
    )
    assert len(new_sect) == 80
    buf[insert_at : insert_at + 80] = new_sect
    struct.pack_into("<I", buf, 32 + 4, seg0_sz + 80)     # LC_SEGMENT_64 cmdsize
    struct.pack_into("<I", buf, 32 + 64, nsects0 + 1)     # LC_SEGMENT_64 nsects
    struct.pack_into("<I", buf, 20, sizeofcmds + 80)      # mach_header_64.sizeofcmds

    # 5. Recompute all 156 SHA-256 16-KiB page hashes in LC_CODE_SIGNATURE CodeDirectory
    csoff = 0x26FDF0
    sb_magic, sb_len, sb_cnt = struct.unpack_from(">III", buf, csoff)
    assert sb_magic == 0xFADE0CC0
    updated_cd = False
    for i in range(sb_cnt):
        btype, boff = struct.unpack_from(">II", buf, csoff + 12 + i * 8)
        cd = csoff + boff
        bm = struct.unpack_from(">I", buf, cd)[0]
        if bm == 0xFADE0C02:
            _, _, ver, flags, hashOff, identOff, nSpecial, nCode, codeLimit, hashSize, hashType, plat, pageSize = (
                struct.unpack_from(">IIIIIIIIIBBBB", buf, cd)
            )
            assert hashSize == 32 and hashType == 2 and codeLimit == csoff
            psz = 1 << pageSize
            for pg in range(nCode):
                start = pg * psz
                end = min(start + psz, codeLimit)
                digest = hashlib.sha256(buf[start:end]).digest()
                buf[cd + hashOff + pg * 32 : cd + hashOff + (pg + 1) * 32] = digest
            updated_cd = True
    assert updated_cd

    dst_bin = os.path.join(DST_BUNDLE, "reims-graphics")
    with open(dst_bin, "wb") as wf:
        wf.write(buf)
    print(
        f"OK wrote patched reims-graphics ({len(buf)} bytes, {len(all_selectors)} selectors, "
        f"init_end=0x{pc:x}, imp_end=0x{imp_cursor:x}, str_end=0x{str_cursor:x}, {nCode} SHA-256 slots) -> {dst_bin}"
    )


if __name__ == "__main__":
    main()
