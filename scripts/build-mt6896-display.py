#!/usr/bin/env python3
"""Build libNativeLegacyDisplay.late.a for PJH110 (MT6896 / iPadOS 17.7.11 21H461).

Compiles GopFramebuffer (NativeLegacyDisplay + NativeGOPPresenter),
AppleKeyStoreState (NativeKeyStoreEvents), and MT6896 Pjh110DisplayGlue,
stages late C++ initializers with llvm-objcopy, audits all 358 vtable slots of
NativeLegacyDisplay, and binds IOMobileFramebufferLegacy / IOSurface / vsync
symbols to verified iPadOS 17.7.11 (21H461) prelinked VAs.
"""
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path.cwd()
DEVICE = Path(os.environ.get("UNIXNU_DEVICE") or Path(__file__).resolve().parents[1])
OUT = ROOT / "build/native-legacy-display"
OUT.mkdir(parents=True, exist_ok=True)

sys.path.insert(0, str(ROOT / "kits/XnuPrelink"))
from native_prelink import macho

sys.path.insert(0, str(ROOT / "scripts"))
from kernel_target import ARCH, IOS_VERSION, TRIPLE

if ARCH != "arm64" or IOS_VERSION.split(".")[0] != "17":
    raise SystemExit("build-mt6896-display.py only supports arm64 iPadOS 17.7.11 (21H461)")

# Verified iPadOS 17.7.11 (21H461) IOMobileGraphicsFamily + IOSurface VAs
# (extracted and verified directly against PJH110 prelinked 21H461 kernel.macho).
PURE_SLOTS = [211, 213, 245, 246, 306, 307, 337, 338, 345]
OWNED_EXPLICIT = [0, 1, 7, 14, 44, 84, 86, 87, 141, 155, 184, 188, 288, 290, 296, 301]

IOMFB_LEGACY_21H461_FIXED = {
    "__ZN25IOMobileFramebufferLegacyC2EPK11OSMetaClass": 0xFFFFFFF0057865CC,
    "__ZN25IOMobileFramebufferLegacyD2Ev": 0xFFFFFFF005786618,
    "__ZN25IOMobileFramebufferLegacy10gMetaClassE": 0xFFFFFFF006B35940,
    "__ZTV25IOMobileFramebufferLegacy": 0xFFFFFFF005F38560,
    "_native_legacy_surface_descriptor": 0xFFFFFFF004B9EAD0,
    "_native_legacy_surface_width": 0xFFFFFFF004B9EBBC,
    "_native_legacy_surface_height": 0xFFFFFFF004B9EBC4,
    "_native_legacy_surface_stride": 0xFFFFFFF004B9EBD4,
    "_native_legacy_surface_allocation": 0xFFFFFFF004B9EBFC,
    "_native_legacy_surface_format": 0xFFFFFFF004B9EBAC,
    "_native_legacy_surface_planes": 0xFFFFFFF004B9EBF4,
    "_native_legacy_vsync_notify": 0xFFFFFFF005796720,
    "_native_legacy_set_refresh_properties": 0xFFFFFFF00579EBB8,
}

IOMFB_LEGACY_21H461_SLOTS = {
    0: 0xFFFFFFF005786644, 1: 0xFFFFFFF005786658, 7: 0xFFFFFFF005786664,
    14: 0xFFFFFFF005787030, 21: 0xFFFFFFF005786E20, 44: 0xFFFFFFF005792404,
    79: 0xFFFFFFF00578B0A8, 85: 0xFFFFFFF005787060, 86: 0xFFFFFFF0057872E8,
    87: 0xFFFFFFF00578886C, 111: 0xFFFFFFF00578CB78, 141: 0xFFFFFFF005789080,
    155: 0xFFFFFFF0057972B0, 168: 0xFFFFFFF00579FB24, 169: 0xFFFFFFF0057891D8,
    170: 0xFFFFFFF00578C998, 171: 0xFFFFFFF00578CB00, 172: 0xFFFFFFF00578CB10,
    173: 0xFFFFFFF00578CB90, 174: 0xFFFFFFF00578CBF8, 175: 0xFFFFFFF005792774,
    176: 0xFFFFFFF00578D998, 177: 0xFFFFFFF00578E290, 178: 0xFFFFFFF00578F224,
    179: 0xFFFFFFF005791FFC, 180: 0xFFFFFFF005798404, 181: 0xFFFFFFF005798538,
    182: 0xFFFFFFF00579FB3C, 183: 0xFFFFFFF005797470, 184: 0xFFFFFFF00578CB20,
    185: 0xFFFFFFF00579748C, 186: 0xFFFFFFF0057980E0, 187: 0xFFFFFFF00578CBB4,
    188: 0xFFFFFFF005798184, 189: 0xFFFFFFF0057982BC, 190: 0xFFFFFFF0057974AC,
    191: 0xFFFFFFF0057978B0, 192: 0xFFFFFFF005797D74, 193: 0xFFFFFFF005798014,
    194: 0xFFFFFFF0057977C8, 195: 0xFFFFFFF005795BEC, 196: 0xFFFFFFF005795C08,
    197: 0xFFFFFFF005795C24, 198: 0xFFFFFFF005795E00, 199: 0xFFFFFFF005795C60,
    200: 0xFFFFFFF005795C44, 201: 0xFFFFFFF005795CB8, 202: 0xFFFFFFF005795C7C,
    203: 0xFFFFFFF005795C9C, 204: 0xFFFFFFF005795D10, 205: 0xFFFFFFF005795D5C,
    206: 0xFFFFFFF005795D78, 207: 0xFFFFFFF005795DE4, 208: 0xFFFFFFF005795E14,
    209: 0xFFFFFFF0057960F0, 210: 0xFFFFFFF005794058, 212: 0xFFFFFFF00579FB50,
    214: 0xFFFFFFF005796B7C, 215: 0xFFFFFFF005796D0C, 216: 0xFFFFFFF005796F0C,
    217: 0xFFFFFFF0057893BC, 218: 0xFFFFFFF00578961C, 219: 0xFFFFFFF00578DDE4,
    220: 0xFFFFFFF00579ED9C, 221: 0xFFFFFFF00579EDB4, 222: 0xFFFFFFF00579EDD0,
    223: 0xFFFFFFF00579FB64, 224: 0xFFFFFFF00579FB98, 225: 0xFFFFFFF00579FBCC,
    226: 0xFFFFFFF00579FC00, 227: 0xFFFFFFF00579EDEC, 228: 0xFFFFFFF00579EFB0,
    229: 0xFFFFFFF0057973B8, 230: 0xFFFFFFF00579AE68, 231: 0xFFFFFFF00579A2A8,
    232: 0xFFFFFFF00579A2FC, 233: 0xFFFFFFF005795CD8, 234: 0xFFFFFFF005795CF4,
    235: 0xFFFFFFF00579A318, 236: 0xFFFFFFF00579A338, 237: 0xFFFFFFF00579A354,
    238: 0xFFFFFFF00579A370, 239: 0xFFFFFFF00579A2C4, 240: 0xFFFFFFF00579A2E0,
    241: 0xFFFFFFF00579FC28, 242: 0xFFFFFFF00578B390, 243: 0xFFFFFFF00578B450,
    244: 0xFFFFFFF00579FC48, 247: 0xFFFFFFF00579FC5C, 248: 0xFFFFFFF00579FC74,
    249: 0xFFFFFFF00579FC8C, 250: 0xFFFFFFF00579FCFC, 251: 0xFFFFFFF00579FD10,
    252: 0xFFFFFFF00579FD24, 253: 0xFFFFFFF00579FD38, 254: 0xFFFFFFF00579FD54,
    255: 0xFFFFFFF00579FD68, 256: 0xFFFFFFF00579FD80, 257: 0xFFFFFFF00579FD9C,
    258: 0xFFFFFFF00579FDB8, 259: 0xFFFFFFF00579FDD0, 260: 0xFFFFFFF00579FDE8,
    261: 0xFFFFFFF00579FDFC, 262: 0xFFFFFFF00579FE14, 263: 0xFFFFFFF00579FE2C,
    264: 0xFFFFFFF005796A40, 265: 0xFFFFFFF0057969F8, 266: 0xFFFFFFF00579FE44,
    267: 0xFFFFFFF00579FE60, 268: 0xFFFFFFF00579FE78, 269: 0xFFFFFFF00579FE90,
    270: 0xFFFFFFF00579FEA8, 271: 0xFFFFFFF00579FECC, 272: 0xFFFFFFF00579FEDC,
    273: 0xFFFFFFF00579FEF8, 274: 0xFFFFFFF00579FF08, 275: 0xFFFFFFF00579FF24,
    276: 0xFFFFFFF00579FF40, 277: 0xFFFFFFF00579FF5C, 278: 0xFFFFFFF00579FF78,
    279: 0xFFFFFFF00579FF94, 280: 0xFFFFFFF00579FFAC, 281: 0xFFFFFFF00579FFC4,
    282: 0xFFFFFFF00579FFDC, 283: 0xFFFFFFF00579FFFC, 284: 0xFFFFFFF0057A001C,
    285: 0xFFFFFFF0057A004C, 286: 0xFFFFFFF0057A007C, 287: 0xFFFFFFF00579FA18,
    288: 0xFFFFFFF00579278C, 289: 0xFFFFFFF0057927A4, 290: 0xFFFFFFF005794030,
    291: 0xFFFFFFF0057927C8, 292: 0xFFFFFFF0057927E0, 293: 0xFFFFFFF0057927B4,
    294: 0xFFFFFFF0057A0090, 295: 0xFFFFFFF005795B88, 296: 0xFFFFFFF005795BB4,
    297: 0xFFFFFFF005795BD0, 298: 0xFFFFFFF0057A00BC, 299: 0xFFFFFFF005793694,
    300: 0xFFFFFFF00578D87C, 301: 0xFFFFFFF00579EA5C, 302: 0xFFFFFFF0057A00D0,
    303: 0xFFFFFFF0057985E8, 304: 0xFFFFFFF0057A00E4, 305: 0xFFFFFFF005794040,
    308: 0xFFFFFFF0057A00F4, 309: 0xFFFFFFF00579C5AC, 310: 0xFFFFFFF00579C9D8,
    311: 0xFFFFFFF00579C6C0, 312: 0xFFFFFFF00579CF6C, 313: 0xFFFFFFF00579D228,
    314: 0xFFFFFFF00579D584, 315: 0xFFFFFFF00579D85C, 316: 0xFFFFFFF00579EA44,
    317: 0xFFFFFFF00579AF20, 318: 0xFFFFFFF00579AF40, 319: 0xFFFFFFF0057A0108,
    320: 0xFFFFFFF0057A0124, 321: 0xFFFFFFF0057A0138, 322: 0xFFFFFFF005798AF4,
    323: 0xFFFFFFF0057A014C, 324: 0xFFFFFFF0057A0164, 325: 0xFFFFFFF00579A13C,
    326: 0xFFFFFFF0057A017C, 327: 0xFFFFFFF0057A0190, 328: 0xFFFFFFF0057A01B0,
    329: 0xFFFFFFF0057A01C8, 330: 0xFFFFFFF0057A01E4, 331: 0xFFFFFFF0057A0200,
    332: 0xFFFFFFF0057A0220, 333: 0xFFFFFFF00578CCA8, 334: 0xFFFFFFF00578B2E8,
    335: 0xFFFFFFF00578D91C, 336: 0xFFFFFFF0057A023C, 339: 0xFFFFFFF00579E150,
    340: 0xFFFFFFF005789698, 341: 0xFFFFFFF0057A0254, 342: 0xFFFFFFF0057A026C,
    343: 0xFFFFFFF005796524, 344: 0xFFFFFFF005797224, 346: 0xFFFFFFF00578A428,
    347: 0xFFFFFFF0057941F8, 348: 0xFFFFFFF0057942C0, 349: 0xFFFFFFF005794318,
    350: 0xFFFFFFF0057A0288, 351: 0xFFFFFFF0057A029C, 352: 0xFFFFFFF0057A02AC,
    353: 0xFFFFFFF0057A02BC, 354: 0xFFFFFFF0057970CC, 355: 0xFFFFFFF0057A02D4,
    356: 0xFFFFFFF0057971F8, 357: 0xFFFFFFF00579720C,
}


def run(cmd, **kw):
    return subprocess.check_output([str(x) for x in cmd], timeout=120, **kw)


def require(cond, msg):
    if not cond:
        raise SystemExit(msg)


def sha(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def stage_late_init(src_path: Path, dst_path: Path, init_sym: str) -> None:
    """Pure-Python equivalent of:
      llvm-objcopy --remove-section=__DATA,__mod_init_func --globalize-symbol=<init_sym>
    Disables __DATA,__mod_init_func in place (renaming to __unixnu_noinit with
    S_REGULAR, zero payload, 0 relocs so all section indices and __text bytes
    stay invariant) and promotes init_sym from local to external defined while
    updating LC_DYSYMTAB and all r_extern relocations cleanly for Apple ld.
    """
    buf = bytearray(src_path.read_bytes())
    magic, _, _, _, ncmds, _, _, _ = struct.unpack_from("<IiiIIIII", buf, 0)
    require(magic == 0xFEEDFACF, f"{src_path}: expected 64-bit Mach-O")

    off = 32
    sections = []
    symtab_off = None
    dysymtab_off = None
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", buf, off)
        if cmd == 0x19:  # LC_SEGMENT_64
            nsects = struct.unpack_from("<I", buf, off + 64)[0]
            sec_off = off + 72
            for _s in range(nsects):
                sectname = buf[sec_off : sec_off + 16].split(b"\0", 1)[0].decode("ascii", "replace")
                segname = buf[sec_off + 16 : sec_off + 32].split(b"\0", 1)[0].decode("ascii", "replace")
                _, size, fileoff, _, reloff, nreloc, flags = struct.unpack_from("<QQIIIII", buf, sec_off + 32)
                sections.append((sec_off, segname, sectname, size, fileoff, reloff, nreloc, flags))
                sec_off += 80
        elif cmd == 0x2:  # LC_SYMTAB
            symtab_off = off
        elif cmd == 0xB:  # LC_DYSYMTAB
            dysymtab_off = off
        off += cmdsize

    require(symtab_off is not None, f"{src_path}: missing LC_SYMTAB")

    # 1. Neutralize __DATA,__mod_init_func (S_MOD_INIT_FUNC_POINTERS = 0x9)
    found_init_sec = False
    for sec_off, segname, sectname, size, fileoff, reloff, nreloc, flags in sections:
        if sectname == "__mod_init_func" or (flags & 0xFF) == 0x9:
            found_init_sec = True
            buf[sec_off : sec_off + 16] = b"__unixnu_noinit\0"
            struct.pack_into("<III", buf, sec_off + 56, 0, 0, flags & ~0xFF)
            if fileoff and size:
                buf[fileoff : fileoff + size] = bytes(size)
    require(found_init_sec, f"{src_path}: no __mod_init_func section found")

    # 2. Globalize init_sym and maintain LC_DYSYMTAB ordering (locals, extdefs, undefs)
    symoff, nsyms, stroff, _ = struct.unpack_from("<4I", buf, symtab_off + 8)
    entries = []
    target_idx = None
    for idx in range(nsyms):
        n_strx, n_type, n_sect, n_desc, n_value = struct.unpack_from("<IBBHQ", buf, symoff + idx * 16)
        end = buf.index(b"\0", stroff + n_strx)
        name = buf[stroff + n_strx : end].decode("ascii", "replace")
        entries.append([n_strx, n_type, n_sect, n_desc, n_value, name])
        if name == init_sym and (n_type & 0xE0) == 0 and (n_type & 0x0E) == 0x0E:
            target_idx = idx
    require(target_idx is not None, f"{src_path}: symbol {init_sym} not found")

    if (entries[target_idx][1] & 0x01) == 0:
        entries[target_idx][1] = (entries[target_idx][1] | 0x01) & ~0x10  # N_EXT, clear N_PEXT
        if dysymtab_off is not None:
            iloc, nloc, iext, nextdef, iundef, nundef = struct.unpack_from("<6I", buf, dysymtab_off + 8)
            if iloc <= target_idx < iloc + nloc:
                require(iext == iloc + nloc, f"{src_path}: non-contiguous LC_DYSYMTAB local/extdef ranges")
                # Move target_idx to the start of extdefs (index iloc + nloc - 1)
                new_order = (
                    list(range(0, target_idx))
                    + list(range(target_idx + 1, iloc + nloc))
                    + [target_idx]
                    + list(range(iloc + nloc, nsyms))
                )
                old_to_new = {old: new for new, old in enumerate(new_order)}
                reordered = [entries[old] for old in new_order]
                for new_idx, (n_strx, n_type, n_sect, n_desc, n_value, _) in enumerate(reordered):
                    struct.pack_into("<IBBHQ", buf, symoff + new_idx * 16, n_strx, n_type, n_sect, n_desc, n_value)
                struct.pack_into("<6I", buf, dysymtab_off + 8, iloc, nloc - 1, iext - 1, nextdef + 1, iundef, nundef)
                # Remap every r_extern == 1 relocation in all active sections
                for sec_off, segname, sectname, size, fileoff, reloff, nreloc, flags in sections:
                    if sectname == "__mod_init_func" or (flags & 0xFF) == 0x9:
                        continue
                    for r in range(nreloc):
                        r_addr, r_word = struct.unpack_from("<II", buf, reloff + r * 8)
                        if (r_word >> 27) & 1:
                            old_sym = r_word & 0xFFFFFF
                            new_word = (r_word & ~0xFFFFFF) | old_to_new[old_sym]
                            struct.pack_into("<II", buf, reloff + r * 8, r_addr, new_word)
            else:
                e = entries[target_idx]
                struct.pack_into("<IBBHQ", buf, symoff + target_idx * 16, e[0], e[1], e[2], e[3], e[4])
        else:
            e = entries[target_idx]
            struct.pack_into("<IBBHQ", buf, symoff + target_idx * 16, e[0], e[1], e[2], e[3], e[4])

    dst_path.write_bytes(buf)


def code_bytes(data: bytes) -> bytes:
    info = macho(data)
    sec = next(s for g in info["segments"] for s in g["sections"] if s["name"] == "__text")
    return data[sec["fileoff"] : sec["fileoff"] + sec["size"]]


# 1. Generate OriginalLegacyFramebufferABI.h (exact 358-slot iPadOS 17.7.11 class ABI)
header = """// SPDX-License-Identifier: BSD-2-Clause-Patent
// Generated opaque ABI storage for IOMobileFramebufferLegacy (iPadOS 17.7.11 21H461).
#pragma once
#include <IOKit/IOService.h>
#include <libkern/libkern.h>
struct OriginalLegacySwapRequest;
struct OriginalLegacyStateRequest {uint32_t skipRequested,requested,skipPowered,powered;uint8_t changed;uint8_t pad[11];};
static constexpr unsigned kLegacyVsyncClients=5592;
static constexpr unsigned kRequestRect0=17,kRequestRect1=81,kRequestMasks=792,kRequestOptions=804,kRequestDims=816,kRequestSurfaces=2624;
#define NATIVE_LEGACY_LEAVES(LEAF) LEAF(211) LEAF(245) LEAF(246) LEAF(306) LEAF(307) LEAF(338) LEAF(345)
class IOMobileFramebufferLegacy : public IOService {
 OSDeclareAbstractStructors(IOMobileFramebufferLegacy)
 unsigned char originalPrivate[0x18a0-sizeof(IOService)];
public:
 void installBootDimensions(uint32_t width,uint32_t height) {
  *reinterpret_cast<uint32_t *>(reinterpret_cast<unsigned char *>(this)+5808)=width;
  *reinterpret_cast<uint32_t *>(reinterpret_cast<unsigned char *>(this)+5812)=height;
 }
 const OriginalLegacySwapRequest *pendingSwapRequest() const {
  const OriginalLegacySwapRequest *request=nullptr;
  memcpy(&request,reinterpret_cast<const unsigned char *>(this)+5480,sizeof(request));return request;
 }
 static const OriginalLegacySwapRequest *queuedAfter(const OriginalLegacySwapRequest *request) {
  const OriginalLegacySwapRequest *next=nullptr;
  if(request)memcpy(&next,reinterpret_cast<const unsigned char *>(request)+2960,sizeof(next));
  return next;
 }
 bool activateOnlyPendingSwap(const OriginalLegacySwapRequest *request) {
  auto self=reinterpret_cast<unsigned char *>(this);
  auto bytes=reinterpret_cast<const unsigned char *>(request);
  const void *current=nullptr,*head=nullptr,*tail=nullptr,*next=nullptr,*previous=nullptr;
  memcpy(&current,self+5472,8);memcpy(&head,self+5480,8);memcpy(&tail,self+5488,8);
  if(!request || current || head!=request)return false;
  memcpy(&next,bytes+2960,8);memcpy(&previous,bytes+2968,8);
  if(previous!=self+5480)return false;
  if(next) {
   const void *link=self+5480;
   memcpy(const_cast<unsigned char *>(reinterpret_cast<const unsigned char *>(next))+2968,&link,8);
  } else if(tail!=bytes+2960)return false;
  memcpy(self+5472,&request,8);
  if(next) {memcpy(self+5480,&next,8);}
  else {const void *empty=nullptr,*emptyTail=self+5480;memcpy(self+5480,&empty,8);memcpy(self+5488,&emptyTail,8);}
  return true;
 }
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 IOReturn setProperties(OSObject *) override;
 void systemWillShutdown(IOOptionBits) override;
 IOService *probe(IOService *,SInt32 *) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 IOWorkLoop *getWorkLoop() const override;
 IOReturn newUserClient(task_t,void *,UInt32,IOUserClient **) override;
 IOReturn setPowerState(unsigned long,IOService *) override;
"""
for idx in range(168, 358):
    if idx == 184:
        header += " virtual bool isMainDisplay();\n"
    elif idx == 188:
        header += " virtual IOReturn getDotPitch(uint32_t *);\n"
    elif idx == 213:
        header += " virtual IOReturn supportedFrameInfo(uint32_t,uint32_t *,char *,uint32_t *)=0;\n"
    elif idx == 249:
        header += " virtual void getDisplayDimensions(uint32_t *,uint32_t *);\n"
    elif idx == 288:
        header += " virtual bool startHardware();\n"
    elif idx == 290:
        header += " virtual void kickSwapQueue();\n"
    elif idx == 295:
        header += " virtual void completeCurrentSwap();\n"
    elif idx == 296:
        header += " virtual bool validateSwap(const OriginalLegacySwapRequest *);\n"
    elif idx == 301:
        header += " virtual bool getRefreshAttributes(uint64_t *,bool);\n"
    elif idx == 337:
        header += " virtual IOReturn collectCompletionReports(uint32_t,void *,uint32_t *,uint32_t)=0;\n"
    elif idx == 354:
        header += " virtual int applyStateRequest(OriginalLegacyStateRequest *,bool);\n"
    elif idx in PURE_SLOTS:
        header += f" virtual __attribute__((noreturn)) void opaque{idx}()=0;\n"
    else:
        header += f' virtual __attribute__((deprecated("Unclassified ABI"))) void opaque{idx}();\n'
header += '};\nstatic_assert(sizeof(IOMobileFramebufferLegacy)==0x18a0,"Actual original instance extent");\n'
(OUT / "OriginalLegacyFramebufferABI.h").write_text(header, encoding="utf-8")

# 1b. Wrap every NativeLegacyDisplay user client so the 20H392/21H461 display
# ABI bridge in Pjh110DisplayGlue.cpp is applied to backboardd's clients too.
# Upstream NativeLegacyDisplay::newUserClient calls the base Apple method
# directly; inject one call at that site when the pinned core is clean.
def ensure_nativelegacy_userclient_hook() -> None:
    src = ROOT / "drivers/GopFramebuffer/NativeLegacyDisplay.cpp"
    text = src.read_text(encoding="utf-8")
    if "pjh110_display_wrap_user_client" in text:
        return
    decl_anchor = 'extern "C" void native_legacy_client_observed(IOReturn,IOUserClient *);\n'
    decl = 'extern "C" IOReturn pjh110_display_wrap_user_client(task_t,void *,UInt32,IOUserClient *,IOUserClient **);\n'
    old = '''    IOReturn newUserClient(task_t task,void *security,UInt32 type,IOUserClient **client) override {
        native_legacy_client_enter(task,type);
        IOReturn status=IOMobileFramebufferLegacy::newUserClient(task,security,type,client);
        native_legacy_client_observed(status,status==kIOReturnSuccess && client?*client:nullptr);return status;
    }
'''
    new = '''    IOReturn newUserClient(task_t task,void *security,UInt32 type,IOUserClient **client) override {
        native_legacy_client_enter(task,type);
        IOReturn status=IOMobileFramebufferLegacy::newUserClient(task,security,type,client);
        if(status==kIOReturnSuccess && client && *client) {
            IOUserClient *wrapped=nullptr;
            IOReturn wrapStatus=pjh110_display_wrap_user_client(task,security,type,*client,&wrapped);
            if(wrapStatus==kIOReturnSuccess && wrapped) { *client=wrapped; }
        }
        native_legacy_client_observed(status,status==kIOReturnSuccess && client?*client:nullptr);return status;
    }
'''
    if text.count(decl_anchor) != 1 or text.count(old) != 1:
        raise SystemExit("NativeLegacyDisplay.cpp no longer matches the expected upstream newUserClient hook site")
    text = text.replace(decl_anchor, decl_anchor + decl, 1).replace(old, new, 1)
    src.write_text(text, encoding="utf-8")


ensure_nativelegacy_userclient_hook()

# 2. Build NativeLegacyDisplay and NativeGOPPresenter via upstream build-arm-driver.py
print(run(["python3", ROOT / "scripts/build-arm-driver.py", "NativeLegacyDisplay"], text=True), end="")
print(run(["python3", ROOT / "scripts/build-arm-driver.py", "NativeGOPPresenter"], text=True), end="")

# Helper to build a C++ object using XNU's IOPlatformExpert.cpo.json compile record
recipe = ROOT / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
record = json.loads(recipe.read_text(encoding="utf-8").strip().rstrip(","))


def compile_iokit_cpp(src_path: Path, dst_obj: Path, log_path: Path, extra_flags: list[str] | None = None) -> None:
    cmd = []
    args = record["arguments"]
    i = 0
    while i < len(args):
        val = args[i]
        if val == record["file"]:
            cmd.append(str(src_path))
        elif val == "-o":
            cmd.extend(["-o", str(dst_obj)])
            i += 1
        elif val in ("-MF", "-MJ"):
            i += 1
        elif val == "-Xclang" and i + 1 < len(args) and args[i + 1].startswith("-W"):
            i += 1
        elif not val.startswith("-W") and val not in ("-MD", "-MP"):
            cmd.append(val)
        i += 1
    cmd.extend([
        "-Wall", "-Wextra", "-Werror",
        "-Wno-unused-parameter",
        "-Wno-deprecated-declarations",
        "-Wno-c99-designator",
        "-Wno-reorder-init-list",
        "-Wno-deprecated-enum-enum-conversion",
        "-mgeneral-regs-only",
        "-I", str(ROOT / ".cache/xnu-work/osfmk"),
    ])
    if extra_flags:
        cmd.extend(extra_flags)
    res = subprocess.run(cmd, cwd=record["directory"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    log_path.write_text(res.stdout, encoding="utf-8")
    if res.returncode != 0:
        print(res.stdout[-4000:], file=sys.stderr)
        raise SystemExit(f"{src_path.name} compile failed (rc={res.returncode})")


# Compile NativeKeyStoreEvents.cpp with xnu-10063 VNODE_LOOKUP_NOFOLLOW compat
aks_dir = ROOT / "build/apple-key-store-state"
aks_dir.mkdir(parents=True, exist_ok=True)
aks_src = ROOT / "drivers/AppleKeyStoreState/NativeKeyStoreEvents.cpp"
aks_obj = aks_dir / "NativeKeyStoreEvents.o"
compile_iokit_cpp(
    aks_src,
    aks_obj,
    aks_dir / "compile.log",
    extra_flags=["-DVNODE_LOOKUP_NOFOLLOW_ANY=VNODE_LOOKUP_NOFOLLOW"],
)
aks_archive = aks_dir / "libAppleKeyStoreState.a"
aks_archive.unlink(missing_ok=True)
run(["xcrun", "ar", "rcs", aks_archive, aks_obj])
print(f"AppleKeyStoreState: -Werror build passed -> {aks_archive}")

# 3. Audit all 358 vtable slots of NativeLegacyDisplay.o and emit 21H461 bindings
obj = OUT / "NativeLegacyDisplay.o"
raw = obj.read_bytes()
image = macho(raw)
symtab_pos = next(pos for cmd, pos, _ in image["commands"] if cmd == 2)
sy, count, strings, _ = struct.unpack_from("<4I", raw, symtab_pos + 8)
symbols = []
for idx in range(count):
    ix, kind, section, _, va = struct.unpack_from("<IBBHQ", raw, sy + idx * 16)
    symbols.append((raw[strings + ix : raw.index(b"\0", strings + ix)].decode(), va, kind))

vtable_va = next(va for name, va, _ in symbols if name == "__ZTV19NativeLegacyDisplay")
relocations = {}
for segment in image["segments"]:
    for sec in segment["sections"]:
        if sec["va"] <= vtable_va < sec["va"] + sec["size"]:
            ro, rc = struct.unpack_from("<2I", raw, sec["command_offset"] + 56)
            for idx in range(rc):
                offset, bits = struct.unpack_from("<2I", raw, ro + idx * 8)
                if (bits >> 27) & 1 and (bits >> 28) == 0 and ((bits >> 25) & 3) == 3:
                    relocations[sec["va"] + offset] = symbols[bits & 0xFFFFFF][0]

compiled = [relocations.get(vtable_va + 16 + i * 8) for i in range(358)]
require(all(compiled) and (vtable_va + 16 + 358 * 8) not in relocations, "NativeLegacyDisplay must have exact 358 vtable slots")

bindings = dict(IOMFB_LEGACY_21H461_FIXED)
undefined_legacy = {name for name, _, kind in symbols if kind == 1 and "IOMobileFramebufferLegacy" in name}
owned = []
for idx, name in enumerate(compiled):
    if name.startswith(("__ZN19NativeLegacyDisplay", "__ZNK19NativeLegacyDisplay")):
        owned.append(idx)
        require(idx in OWNED_EXPLICIT or idx in PURE_SLOTS, f"Unexpected NativeLegacyDisplay override at slot {idx}: {name}")
        # Also bind super-calls (e.g. IOMobileFramebufferLegacy::start/stop/free/setProperties/...)
        base_sym = name.replace("19NativeLegacyDisplay", "25IOMobileFramebufferLegacy", 1)
        if base_sym in undefined_legacy:
            require(idx in IOMFB_LEGACY_21H461_SLOTS, f"Missing 21H461 VA for super-call slot {idx}: {base_sym}")
            bindings[base_sym] = IOMFB_LEGACY_21H461_SLOTS[idx]
    elif "25IOMobileFramebufferLegacy" in name:
        require(idx not in PURE_SLOTS, f"Unresolved pure virtual at slot {idx}: {name}")
        require(idx in IOMFB_LEGACY_21H461_SLOTS, f"Missing 21H461 VA for slot {idx}: {name}")
        bindings[name] = IOMFB_LEGACY_21H461_SLOTS[idx]
    else:
        require(idx < 168, f"Unexpected non-Legacy symbol at slot {idx}: {name}")

require(owned == sorted(OWNED_EXPLICIT + PURE_SLOTS), f"Unexpected owned slot list: {owned}")
bound_legacy = {name for name in bindings if "IOMobileFramebufferLegacy" in name}
missing_legacy = sorted(undefined_legacy - bound_legacy)
require(not missing_legacy, f"Unbound IOMobileFramebufferLegacy symbols: {missing_legacy}")

asm = OUT / "original-bindings.S"
asm.write_text("".join(f".globl {name}\n.set {name}, {va:#x}\n" for name, va in sorted(bindings.items())), encoding="utf-8")
sdk = run(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], text=True).strip()
bindings_obj = OUT / "original-bindings.o"
run(["xcrun", "clang", "-target", TRIPLE, "-isysroot", sdk, "-c", asm, "-o", bindings_obj])

# 4. Stage late C++ initializers without Homebrew llvm-objcopy
legacy_late = OUT / "NativeLegacyDisplay.late.o"
stage_late_init(obj, legacy_late, "__GLOBAL__sub_I_NativeLegacyDisplay.cpp")
require(code_bytes(raw) == code_bytes(legacy_late.read_bytes()), "NativeLegacyDisplay __text altered by late staging")

gop_obj = ROOT / "build/native-gop-presenter/NativeGOPPresenter.o"
gop_late = ROOT / "build/native-gop-presenter/NativeGOPPresenter.late.o"
stage_late_init(gop_obj, gop_late, "__GLOBAL__sub_I_NativeGOPPresenter.cpp")
require(code_bytes(gop_obj.read_bytes()) == code_bytes(gop_late.read_bytes()), "NativeGOPPresenter __text altered by late staging")

aks_late = aks_dir / "NativeKeyStoreEvents.late.o"
stage_late_init(aks_obj, aks_late, "__GLOBAL__sub_I_NativeKeyStoreEvents.cpp")
require(code_bytes(aks_obj.read_bytes()) == code_bytes(aks_late.read_bytes()), "NativeKeyStoreEvents __text altered by late staging")

# 5. Compile MT6896 Pjh110DisplayGlue.cpp using IOPlatformExpert.cpo.json
glue_src = DEVICE / "soc/mt6896/drivers/MtkDisplay/Pjh110DisplayGlue.cpp"
glue_obj = OUT / "Pjh110DisplayGlue.o"
compile_iokit_cpp(glue_src, glue_obj, OUT / "glue-compile.log")

# 5b. Build ShengHidInput NativeHidInput against the original 21H461 IOHIDDevice ABI.
# The 207-slot abstract device vtable and native constructor/destructor VAs
# were verified against the PJH110 prelinked kernel (identical to sheng's
# 21H461 original IOHIDFamily layout).
hid_header = '''// Generated from the qualified original image; opaque private storage only.
#pragma once
#include <IOKit/IOService.h>
#include <IOKit/IOMemoryDescriptor.h>
class IOHIDDevice : public IOService {
 OSDeclareAbstractStructors(IOHIDDevice)
 unsigned char originalPrivate[0xd0-sizeof(IOService)];
public:
 using IOService::setProperty;
 IOReturn Dispatch(IORPC) override;
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 bool setProperty(const OSSymbol *,OSObject *) override;
 bool willTerminate(IOService *,IOOptionBits) override;
 IOReturn configureReport(IOReportChannelList *,IOReportConfigureAction,void *,void *) override;
 IOReturn updateReport(IOReportChannelList *,IOReportUpdateAction,void *,void *) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 bool handleOpen(IOService *,IOOptionBits,void *) override;
 void handleClose(IOService *,IOOptionBits) override;
 bool handleIsOpen(const IOService *) const override;
 bool matchPropertyTable(OSDictionary *,SInt32 *) override;
 IOReturn message(UInt32,IOService *,void *) override;
 IOReturn newUserClient(task_t,void *,UInt32,OSDictionary *,IOUserClient **) override;
'''
for i in range(168, 207):
    if i == 171:
        hid_header += ' virtual OSString *newTransportString() const;\n'
    elif i == 173:
        hid_header += ' virtual OSString *newProductString() const;\n'
    elif i == 180:
        hid_header += ' virtual IOReturn newReportDescriptor(IOMemoryDescriptor **) const=0;\n'
    elif i == 181:
        hid_header += ' virtual IOReturn handleReport(IOMemoryDescriptor *,unsigned,IOOptionBits);\n'
    else:
        hid_header += f' virtual __attribute__((deprecated("Unqualified prototype: never call from source"))) void opaque{i}();\n'
hid_header += '};\nstatic_assert(sizeof(IOHIDDevice)==0xd0,"Original device instance size");\n'
(OUT / "OriginalHidDeviceABI.h").write_text(hid_header, encoding="utf-8")

hid_src = ROOT / "drivers/ShengHidInput/NativeHidInput.cpp"
require(hid_src.is_file(), "ShengHidInput NativeHidInput.cpp missing (select component ShengHidInput)")
hid_obj = OUT / "NativeHidInput.o"
compile_iokit_cpp(
    hid_src,
    hid_obj,
    OUT / "hid-compile.log",
    extra_flags=["-I", str(OUT)],
)
hid_late = OUT / "NativeHidInput.late.o"
stage_late_init(hid_obj, hid_late, "__GLOBAL__sub_I_NativeHidInput.cpp")
require(code_bytes(hid_obj.read_bytes()) == code_bytes(hid_late.read_bytes()),
        "NativeHidInput __text altered by late staging")

# Original IOHIDFamily 21H461 IOHIDDevice vtable (207 slots) from the
# verified prelinked kernel. Every non-overridden IOHIDDevice slot that
# NativeHidInput references in its vtable is bound to its exact original
# method address, as build-sheng-hid-input.py does.
HID_IOHIDDEVICE_SLOTS_21H461 = [
    0xFFFFFFF004AD951C, 0xFFFFFFF004AD9520, 0xFFFFFFF00783BF08, 0xFFFFFFF00783BCEC,
    0xFFFFFFF00783BEE0, 0xFFFFFFF00783BED0, 0xFFFFFFF00783BF1C, 0xFFFFFFF004AD9524,
    0xFFFFFFF007839EC0, 0xFFFFFFF00783BD64, 0xFFFFFFF00783BDCC, 0xFFFFFFF00783BDDC,
    0xFFFFFFF004B0B55C, 0xFFFFFFF00783C178, 0xFFFFFFF004AD95FC, 0xFFFFFFF00789B8B4,
    0xFFFFFFF00789B7A0, 0xFFFFFFF00789B68C, 0xFFFFFFF00789DC7C, 0xFFFFFFF00789DE54,
    0xFFFFFFF00789BF3C, 0xFFFFFFF004AD9590, 0xFFFFFFF00789AFA8, 0xFFFFFFF004ADCED0,
    0xFFFFFFF00789C12C, 0xFFFFFFF00789C190, 0xFFFFFFF00789C1F4, 0xFFFFFFF00789C278,
    0xFFFFFFF00789C2F8, 0xFFFFFFF00789C380, 0xFFFFFFF00789BE24, 0xFFFFFFF00789C09C,
    0xFFFFFFF00789C0E4, 0xFFFFFFF00789BDD0, 0xFFFFFFF00789BFF4, 0xFFFFFFF00789C048,
    0xFFFFFFF00789B27C, 0xFFFFFFF00789B464, 0xFFFFFFF00789B578, 0xFFFFFFF00789B144,
    0xFFFFFFF00789B1AC, 0xFFFFFFF00789B214, 0xFFFFFFF00789B0DC, 0xFFFFFFF0078AC6B4,
    0xFFFFFFF00789B138, 0xFFFFFFF00789DBD0, 0xFFFFFFF00789DFE8, 0xFFFFFFF00789DCFC,
    0xFFFFFFF00789DD38, 0xFFFFFFF00789DF10, 0xFFFFFFF00789DED4, 0xFFFFFFF00789E0C0,
    0xFFFFFFF00789E230, 0xFFFFFFF00789E3A0, 0xFFFFFFF00789ED68, 0xFFFFFFF00789E4C0,
    0xFFFFFFF00789E8C8, 0xFFFFFFF00789E770, 0xFFFFFFF00789EA18, 0xFFFFFFF00789EB68,
    0xFFFFFFF00789EC08, 0xFFFFFFF00789C514, 0xFFFFFFF00789C5CC, 0xFFFFFFF00789CAF4,
    0xFFFFFFF00789CA68, 0xFFFFFFF00789C75C, 0xFFFFFFF00789C880, 0xFFFFFFF00789C70C,
    0xFFFFFFF00789C67C, 0xFFFFFFF00789C958, 0xFFFFFFF00789C9FC, 0xFFFFFFF00789CCB0,
    0xFFFFFFF00789D3CC, 0xFFFFFFF00789DBB4, 0xFFFFFFF0078A1CEC, 0xFFFFFFF0078A5A64,
    0xFFFFFFF004ADB0E4, 0xFFFFFFF0078A7600, 0xFFFFFFF0078B8DE8, 0xFFFFFFF0078C0CDC,
    0xFFFFFFF0078A8884, 0xFFFFFFF004ADAEA4, 0xFFFFFFF004ADAEB0, 0xFFFFFFF0078ADCCC,
    0xFFFFFFF0078A2EBC, 0xFFFFFFF0078A1C58, 0xFFFFFFF004AD98EC, 0xFFFFFFF004ADAEBC,
    0xFFFFFFF0078A83D0, 0xFFFFFFF0078A8530, 0xFFFFFFF0078A8654, 0xFFFFFFF004ADC3AC,
    0xFFFFFFF004ADC824, 0xFFFFFFF004ADC93C, 0xFFFFFFF0078A83C8, 0xFFFFFFF0078A8144,
    0xFFFFFFF0078A4C18, 0xFFFFFFF0078A4EB0, 0xFFFFFFF0078A8364, 0xFFFFFFF0078AC020,
    0xFFFFFFF0078ABF64, 0xFFFFFFF004ADB4CC, 0xFFFFFFF0078A3F5C, 0xFFFFFFF0078AF2E8,
    0xFFFFFFF0078AB460, 0xFFFFFFF0078AF090, 0xFFFFFFF0078AF124, 0xFFFFFFF0078AF1B8,
    0xFFFFFFF0078A2354, 0xFFFFFFF0078A25F0, 0xFFFFFFF0078A3F6C, 0xFFFFFFF0078A3FE0,
    0xFFFFFFF0078A4010, 0xFFFFFFF0078A4254, 0xFFFFFFF0078A4024, 0xFFFFFFF0078A4038,
    0xFFFFFFF0078A4310, 0xFFFFFFF0078A43CC, 0xFFFFFFF0078A4624, 0xFFFFFFF0078A3F64,
    0xFFFFFFF0078AF770, 0xFFFFFFF0078AF7B8, 0xFFFFFFF0078AF814, 0xFFFFFFF0078AF858,
    0xFFFFFFF0078AF888, 0xFFFFFFF0078AFAFC, 0xFFFFFFF0078AFC70, 0xFFFFFFF0078B018C,
    0xFFFFFFF0078B0240, 0xFFFFFFF0078B02C0, 0xFFFFFFF0078B0340, 0xFFFFFFF0078AF634,
    0xFFFFFFF004ADCCB4, 0xFFFFFFF0078A5050, 0xFFFFFFF0078A5394, 0xFFFFFFF0078A5430,
    0xFFFFFFF0078A4FE4, 0xFFFFFFF0078A4FF8, 0xFFFFFFF0078A51DC, 0xFFFFFFF0078A5424,
    0xFFFFFFF004ADC978, 0xFFFFFFF0078AF5EC, 0xFFFFFFF0078AF668, 0xFFFFFFF0078AF678,
    0xFFFFFFF0078B0B4C, 0xFFFFFFF0078B2F98, 0xFFFFFFF0078B2F5C, 0xFFFFFFF0078B4CBC,
    0xFFFFFFF0078B787C, 0xFFFFFFF0078B8810, 0xFFFFFFF0078B90F8, 0xFFFFFFF0078B9100,
    0xFFFFFFF0078B3AC0, 0xFFFFFFF0078B47E8, 0xFFFFFFF0078B8C34, 0xFFFFFFF0078C0B94,
    0xFFFFFFF0078C0BE4, 0xFFFFFFF0078C0C2C, 0xFFFFFFF0078C0C80, 0xFFFFFFF0078C0CC8,
    0xFFFFFFF0078C0CD0, 0xFFFFFFF0078BDF78, 0xFFFFFFF0078BDF84, 0xFFFFFFF0078BF810,
    0xFFFFFFF0078BF96C, 0xFFFFFFF0078C0278, 0xFFFFFFF0078C02E0, 0xFFFFFFF0078C0CD8,
    0xFFFFFFF004ADC3A0, 0xFFFFFFF004ADC3A8, 0xFFFFFFF004ADB680, 0xFFFFFFF004ADCFDC,
    0xFFFFFFF004ADCFE4, 0xFFFFFFF004ADCFEC, 0xFFFFFFF004ADCFF4, 0xFFFFFFF004ADCFFC,
    0xFFFFFFF004ADD004, 0xFFFFFFF004ADD00C, 0xFFFFFFF004ADD014, 0xFFFFFFF004ADD06C,
    0xFFFFFFF00785C480, 0xFFFFFFF004ADD0C4, 0xFFFFFFF004ADD160, 0xFFFFFFF004ADD294,
    0xFFFFFFF004ADDC54, 0xFFFFFFF004ADDC44, 0xFFFFFFF004ADDC68, 0xFFFFFFF004ADDD74,
    0xFFFFFFF004ADDEA8, 0xFFFFFFF004ADDF34, 0xFFFFFFF004ADDF50, 0xFFFFFFF004ADDF68,
    0xFFFFFFF004ADE02C, 0xFFFFFFF004ADE184, 0xFFFFFFF004ADE1A4, 0xFFFFFFF004ADE1C4,
    0xFFFFFFF004ADE1CC, 0xFFFFFFF004ADE1D4, 0xFFFFFFF004ADE6D0, 0xFFFFFFF004ADE75C,
    0xFFFFFFF004ADD378, 0xFFFFFFF004ADE890, 0xFFFFFFF004ADEA2C, 0xFFFFFFF004ADEB38,
    0xFFFFFFF004ADECA8, 0xFFFFFFF004ADF42C, 0xFFFFFFF004ADF434,
]

hid_raw = hid_obj.read_bytes()
hid_image = macho(hid_raw)
hid_symtab = next(pos for cmd, pos, _ in hid_image["commands"] if cmd == 2)
hid_sy, hid_count, hid_strings, _ = struct.unpack_from("<4I", hid_raw, hid_symtab + 8)
hid_symbols = []
for idx in range(hid_count):
    ix, kind, section, _, va = struct.unpack_from("<IBBHQ", hid_raw, hid_sy + idx * 16)
    hid_symbols.append((hid_raw[hid_strings + ix : hid_raw.index(b"\0", hid_strings + ix)].decode("ascii", "replace"), va, kind))
hid_vt = next(va for name, va, _ in hid_symbols if name == "__ZTV14NativeHidInput")
hid_relocs = {}
for segment in hid_image["segments"]:
    for sec in segment["sections"]:
        if sec["va"] <= hid_vt < sec["va"] + sec["size"]:
            ro, rc = struct.unpack_from("<2I", hid_raw, sec["command_offset"] + 56)
            for idx in range(rc):
                offset, bits = struct.unpack_from("<2I", hid_raw, ro + idx * 8)
                if (bits >> 27) & 1 and (bits >> 28) == 0 and ((bits >> 25) & 3) == 3:
                    hid_relocs[sec["va"] + offset] = hid_symbols[bits & 0xFFFFFF][0]
hid_compiled = [hid_relocs.get(hid_vt + 16 + idx * 8) for idx in range(207)]
require(all(hid_compiled) and (hid_vt + 16 + 207 * 8) not in hid_relocs,
        "NativeHidInput must have exact 207-slot IOHIDDevice vtable")
hid_bindings = {
    "__ZN11IOHIDDeviceC2EPK11OSMetaClass": 0xFFFFFFF004AD94F8,
    "__ZN11IOHIDDeviceD2Ev": 0xFFFFFFF004AD9518,
    "__ZN11IOHIDDevice10gMetaClassE": 0xFFFFFFF006AE6FA0,
    "__ZTV11IOHIDDevice": 0xFFFFFFF005D045B0,
}
hid_owned = []
for idx, name in enumerate(hid_compiled):
    if name.startswith(("__ZN14NativeHidInput", "__ZNK14NativeHidInput")):
        hid_owned.append(idx)
    elif "11IOHIDDevice" in name:
        hid_bindings[name] = HID_IOHIDDEVICE_SLOTS_21H461[idx]
hid_asm = OUT / "hid-original-bindings.S"
hid_asm.write_text("".join(f".globl {name}\n.set {name}, {va:#x}\n" for name, va in sorted(hid_bindings.items())), encoding="utf-8")
hid_bindings_obj = OUT / "hid-original-bindings.o"
run(["xcrun", "clang", "-target", TRIPLE, "-isysroot", sdk, "-c", str(hid_asm), "-o", str(hid_bindings_obj)])

# 5c. Compile PJH110 physical buttons / HID glue, FocalTech FT3683G touch, and MTU3 USB CDC-ACM serial.
mtk_input_dir = DEVICE / "soc/mt6896/drivers/MtkInput"
input_src = mtk_input_dir / "Pjh110Input.cpp"
touch_src = mtk_input_dir / "Pjh110Touch.cpp"
usb_src = DEVICE / "soc/mt6896/drivers/MtkUsb/Pjh110UsbSerial.cpp"
input_obj = OUT / "Pjh110Input.o"
touch_obj = OUT / "Pjh110Touch.o"
usb_obj = OUT / "Pjh110UsbSerial.o"
compile_iokit_cpp(input_src, input_obj, OUT / "input-compile.log")
compile_iokit_cpp(touch_src, touch_obj, OUT / "touch-compile.log")
compile_iokit_cpp(usb_src, usb_obj, OUT / "usb-compile.log")

# 6. Archive into build/native-legacy-display/libNativeLegacyDisplay.late.a and write build-report.json
archive = OUT / "libNativeLegacyDisplay.late.a"
archive.unlink(missing_ok=True)
run(["xcrun", "ar", "rcs", archive, legacy_late, bindings_obj, gop_late, aks_late, glue_obj,
     hid_late, hid_bindings_obj, input_obj, touch_obj, usb_obj])

sources = [
    ROOT / "drivers/GopFramebuffer/NativeLegacyDisplay.cpp",
    ROOT / "drivers/GopFramebuffer/NativeGOPPresenter.cpp",
    ROOT / "drivers/AppleKeyStoreState/NativeKeyStoreEvents.cpp",
    ROOT / "drivers/ShengHidInput/NativeHidInput.cpp",
    input_src,
    touch_src,
    usb_src,
]
report = {
    "source_sha256": {str(p.relative_to(ROOT)) if p.is_relative_to(ROOT) else str(p): sha(p) for p in sources},
    "glue_source_sha256": sha(glue_src),
    "generated_abi_sha256": sha(OUT / "OriginalLegacyFramebufferABI.h"),
    "generated_hid_abi_sha256": sha(OUT / "OriginalHidDeviceABI.h"),
    "archive_sha256": sha(archive),
    "virtual_entries": 358,
    "owned_entries": owned,
    "binding_count": len(bindings),
    "hid_binding_count": len(hid_bindings),
    "hid_owned_slots": hid_owned,
}
(OUT / "build-report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
print(
    f"MtkDisplay: PASS 358 vtable slots ({len(owned)} overrides, {len(bindings)} 21H461 bindings) -> "
    f"{archive} ({archive.stat().st_size} bytes)"
)
