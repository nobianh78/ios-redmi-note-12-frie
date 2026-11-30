#!/bin/bash
# Make xnu-8796 (macOS 13.5) build with Xcode 16's clang as plain arm64 (no PAC) for non-Apple cores,
# entirely from open source.
# Usage: fix-xcode16.sh <xnu-source-dir>
#
# 1. uio_stackbuf_t is `char` with 8-byte alignment; newer clang rejects arrays of it
#    ("size of array element ... isn't a multiple of its alignment"). Later xnu replaced it with the
#    UIO_STACKBUF() macro, an aligned char array; do the same at every declaration.
set -euo pipefail
src="${1:?xnu source dir}"

files=$(grep -rl 'uio_stackbuf_t' "$src/bsd" "$src/osfmk" "$src/iokit" "$src/security" 2>/dev/null || true)
for f in $files; do
  perl -pi -e 's/\buio_stackbuf_t\s+(\w+)\s*\[([^\]]+)\]/char $1\[$2\] __attribute__((aligned(_Alignof(union iovecs))))/g' "$f"
done
left=$(grep -rn 'uio_stackbuf_t\s\+\w\+\s*\[' $files 2>/dev/null || true)
if [ -n "$left" ]; then echo "fix-xcode16: unconverted declarations:"; echo "$left"; exit 1; fi
echo "fix-xcode16: converted uio_stackbuf_t arrays in $(echo "$files" | grep -c . || true) files"

# 2. Plain arm64 (no PAC) only: osfmk/arm/pmap/pmap.h declares `bool reserved10;` in both the
#    !CONFIG_ROSETTA and the !HAS_APPLE_PAC branches of struct pmap. Apple always builds arm64e, so the
#    duplicate never fires there. Rename the PAC placeholder (padding only, never referenced).
pmap_h="$src/osfmk/arm/pmap/pmap.h"
perl -0pi -e 's/(#if HAS_APPLE_PAC\s*\n\s*bool disable_jop;\s*\n#else\s*\n\s*bool )reserved10;/${1}reserved10_nopac;/' "$pmap_h"
grep -q 'reserved10_nopac' "$pmap_h" || { echo "fix-xcode16: pmap.h reserved10 fix did not apply"; exit 1; }
echo "fix-xcode16: renamed duplicate pmap reserved10 (no-PAC build)"

# 3. Build the ARM64 machine-dependent layer from source instead of Apple's closed library.
#    The macOS config leaves the 20 files gated on nos_arm_asm / nos_arm_pmap in osfmk/conf/files.arm64
#    (start.s, locore.s, pmap, copyio, ...) out of the build and force-loads a prebuilt, arm64e-only
#    lib<MACHINE>.os.<CONFIG>.a from the KDK (makedefs/MakeInc.def). Enable the open sources, and drop
#    PPL (config_pmap_ppl): it needs Apple's APRR/GXF hardware, which Cortex cores do not have.
master="$src/config/MASTER.arm64.MacOSX"
#    mockfs (the first root: one in-memory Mach-O served as /sbin/launchd) is no longer configured: the
#    root is now an HFS+ ramdisk (P2, below), and mockfs would claim md0 first at root-mount time.
perl -pi -e 's/^(#\s*KERNEL_BASE\s*=\s*\[\s*arm64) config_pmap_ppl /$1 nos_arm_asm nos_arm_pmap /' "$master"
grep -q 'KERNEL_BASE.*nos_arm_asm nos_arm_pmap' "$master" || { echo "fix-xcode16: MASTER nos_arm fix did not apply"; exit 1; }
! grep -q 'KERNEL_BASE.*config_pmap_ppl' "$master" || { echo "fix-xcode16: config_pmap_ppl still set"; exit 1; }

makedef="$src/makedefs/MakeInc.def"
perl -pi -e 's/^(\s*LDFLAGS_KERNEL_ONLY \+= -rdynamic) -Wl,-force_load,\$\(KDKROOT\)\/System\/Library\/KernelSupport\/lib\S+\.a\s*$/$1\n/' "$makedef"
! grep -q 'force_load,$(KDKROOT)/System/Library/KernelSupport' "$makedef" || { echo "fix-xcode16: closed lib force_load still present"; exit 1; }
echo "fix-xcode16: building arm64 machine layer from source (nos_arm_asm nos_arm_pmap, no PPL, no KDK lib)"

# 4. Three nos_arm files are not published: amcc_rorgn_ppl.c (PPL only, PPL is off), amcc_rorgn_common.c
#    (Apple AMCC read-only region; MT6768 has no AMCC) and kpc.c (Apple PMU counters).
#    Stub the AMCC region with the same semantics xnu uses when KTRR/CTRR is off, and supply a kpc.c
#    that reports zero counters (disabling kpc instead breaks ast.c, which always includes kperf_kpc.h).
cat > "$src/osfmk/arm64/amcc_rorgn_common.c" <<'EOF'
/* Stub for non-Apple SoCs: no AMCC/CTRR read-only region (matches xnu's !KTRR && !CTRR behaviour). */
#include <mach/vm_types.h>
#include <stdbool.h>
vm_offset_t rorgn_begin = 0;
vm_offset_t rorgn_end = 0;
void rorgn_stash_range(void) {}
void rorgn_lockdown(void) {}
bool rorgn_contains(vm_offset_t addr, vm_size_t size, bool defval) { (void)addr; (void)size; return defval; }

/* Unpublished pmap-cs / I/O-filter hooks (declared in vm/pmap.h): no PPL, no code-signing monitor. */
int pmap_cs_configuration(void) { return 0; }
bool pmap_has_iofilter_protected_write(void) { return false; }

/* PPL monitor entry (arm_vm_init.c calls it unconditionally): nothing to enable without PPL. */
void ml_enable_monitor(void) {}
EOF
cp "$(dirname "$0")/kpc_stub.c" "$src/osfmk/arm64/kpc.c"
echo "fix-xcode16: stubbed amcc_rorgn_common.c and arm64 kpc.c"

# 5. pmap.c unconditionally includes arm64/ppl/sart.h and uat.h (unpublished) and calls only
#    sart_bootstrap() / uat_bootstrap(): Apple's SART and GPU UAT IOMMUs. No such hardware on MT6768.
mkdir -p "$src/osfmk/arm64/ppl"
for hw in sart uat; do
  HW=$(echo "$hw" | tr a-z A-Z)   # not ${hw^^}: macOS /bin/bash is 3.2
  cat > "$src/osfmk/arm64/ppl/$hw.h" <<EOF
/* Stub: Apple $HW hardware is absent on non-Apple SoCs (fix-xcode16.sh). */
#pragma once
static inline void ${hw}_bootstrap(void) {}
EOF
done
echo "fix-xcode16: stubbed arm64/ppl/sart.h and uat.h"

# 6. pmap.c's !XNU_MONITOR (no PPL) branch has rotted, since Apple builds this config with PPL:
#    a. ptep_get_iommu() (unpublished) is only used in panic messages: print the PTE pointer instead.
#    b. pmap_phys_write_disable() is called before its static definition: add a forward declaration.
#    c. pmap_ppl_(un)lockdown_pages() are PPL-only page lockdown: without PPL there is nothing to do.
pmap_c="$src/osfmk/arm/pmap/pmap.c"
perl -pi -e 's/ptep_get_iommu\(pte_p\)/(void *)(pte_p)/g' "$pmap_c"
perl -0pi -e 's/(#include <sys\/cdefs\.h>\n)/$1\nstatic void pmap_phys_write_disable(vm_address_t va); \/* fix-xcode16 *\/\n/' "$pmap_c"
perl -0pi -e 's/#else\n(\s*)pmap_ppl_(un)?lockdown_pages\(kva, size, 0, ppl_writable\);\n/#else\n$1(void)kva; (void)size; (void)ppl_writable; \/* no PPL: no lockdown *\/\n/g' "$pmap_c"
! grep -q 'ptep_get_iommu' "$pmap_c" || { echo "fix-xcode16: ptep_get_iommu left"; exit 1; }
grep -q 'static void pmap_phys_write_disable(vm_address_t va); /\* fix-xcode16' "$pmap_c" || { echo "fix-xcode16: forward decl missing"; exit 1; }
test "$(grep -c 'no PPL: no lockdown' "$pmap_c")" -eq 2 || { echo "fix-xcode16: lockdown stubs not applied"; exit 1; }
echo "fix-xcode16: patched pmap.c no-PPL branch"

# 7. Assembly touches Apple-only system registers by name (CPU_OVRD, CPU_CFG, ...). VMAPPLE has no
#    header defining them, and Cortex cores do not implement them. Architectural registers are named
#    *_EL0..3 or are one of a few PSTATE/special names; anything else is Apple's: reads give 0,
#    writes are dropped (same rule as for implementation-defined registers elsewhere in this port).
for s in "$src"/osfmk/arm64/*.s "$src"/osfmk/arm/*.s; do
  [ -f "$s" ] || continue
  perl -pi -e '
    BEGIN { %arch = map { $_ => 1 } qw(DAIF DAIFSet DAIFClr NZCV FPCR FPSR SPSel CurrentEL PAN UAO DIT SSBS TCO) }
    sub apple { my $r = shift; $r =~ /^[A-Z][A-Z0-9_]*$/ && $r !~ /_EL[0-3]$/ && !$arch{$r} }
    if (/^(\s*)mrs\s+(x\d+|w\d+)\s*,\s*([A-Za-z_][A-Za-z0-9_]*)\s*(\/\/.*)?$/ && apple($3)) {
      $_ = "$1mov\t$2, #0\t// fix-xcode16: Apple-only $3\n"; print STDERR "  $ARGV:$.: mrs $3\n";
    } elsif (/^(\s*)msr\s+([A-Za-z_][A-Za-z0-9_]*)\s*,\s*(x\d+|w\d+|#\S+)\s*(\/\/.*)?$/ && apple($2)) {
      $_ = "$1nop\t\t// fix-xcode16: Apple-only $2\n"; print STDERR "  $ARGV:$.: msr $2\n";
    }
    close ARGV if eof;' "$s"
done
echo "fix-xcode16: neutralized Apple-only system registers in arm/arm64 assembly"

# 8. The ARM64 boot core is gated on PPL: `optional a b` needs every option, and arm_init.c,
#    arm_vm_init.c and start.s all list config_pmap_ppl. Their PPL parts are #if XNU_MONITOR inside,
#    so build them on nos_arm_asm alone. Without them _start, gPhysBase, phystokv... are missing.
files_arm64="$src/osfmk/conf/files.arm64"
perl -pi -e 's/^(osfmk\/arm\/arm_init\.c\s+)optional config_pmap_ppl\s*$/$1optional nos_arm_asm\n/;
              s/^(osfmk\/arm64\/arm_vm_init\.c\s+)optional config_pmap_ppl\s*$/$1optional nos_arm_asm\n/;
              s/^(osfmk\/arm64\/start\.s\s+)optional nos_arm_asm config_pmap_ppl\s*$/$1optional nos_arm_asm\n/' "$files_arm64"
for f in arm/arm_init.c arm64/arm_vm_init.c arm64/start.s; do
  grep -qE "^osfmk/$f[[:space:]]+optional nos_arm_asm\$" "$files_arm64" || { echo "fix-xcode16: $f gate not changed"; exit 1; }
done

#    Apple IOMMU descriptors (DART/SART/UAT/NVMe-PPL) and pmap_iommu_* only live in the export list
#    for Apple's kexts; nothing in the kernel calls them, and their code is unpublished. Unexport them.
exports="$src/config/Private.arm64.exports"
perl -ni -e 'print unless /^_(pmap_iommu_\w+|nvme_ppl_get_desc|sart_get_desc|uat_get_desc|t\d+dart_\w+)\s*$/' "$exports"
! grep -qE '^_(pmap_iommu_|t[0-9]+dart_|sart_get_desc|uat_get_desc|nvme_ppl_get_desc)' "$exports" || { echo "fix-xcode16: IOMMU exports left"; exit 1; }
#    Same for the C++ IOUnifiedAddressTranslator (IOKit side of Apple's GPU UAT): exported, no source.
perl -ni -e 'print unless /IOUnifiedAddressTranslator/' "$exports"
! grep -q 'IOUnifiedAddressTranslator' "$exports" || { echo "fix-xcode16: IOUnifiedAddressTranslator exports left"; exit 1; }
echo "fix-xcode16: built boot core without PPL gate, unexported Apple IOMMU descriptors"

# 9. start.s includes arm64/tunables/tunables.s (unpublished) for one macro, APPLY_TUNABLES, which
#    writes per-Apple-SoC HID settings chosen by MIDR. Cortex cores need none: empty macro.
mkdir -p "$src/osfmk/arm64/tunables"
cat > "$src/osfmk/arm64/tunables/tunables.s" <<'EOF'
/* Stub (fix-xcode16.sh): no Apple per-SoC HID tunables on non-Apple cores. */
.macro APPLY_TUNABLES midr, tmp1, tmp2
.endmacro
EOF
echo "fix-xcode16: stubbed arm64/tunables/tunables.s"

# 10. With APPLE_ARM64_ARCH_FAMILY (set for VMAPPLE) CleanPoC_DcacheRegion_Force calls the unpublished
#     CleanPoC_DcacheRegion_Force_nopreempt[_nohid]. Cortex caches really must be cleaned, so route both
#     to the file-local cvac/civac loop CleanPoC_DcacheRegion_internal (not global, hence defined here).
caches="$src/osfmk/arm64/caches_asm.s"
cat >> "$caches" <<'EOF'

/* fix-xcode16: unpublished nopreempt variants -> real cache clean loop (callers already block preemption) */
	.text
	.align 2
	.globl EXT(CleanPoC_DcacheRegion_Force_nopreempt)
	.globl EXT(CleanPoC_DcacheRegion_Force_nopreempt_nohid)
LEXT(CleanPoC_DcacheRegion_Force_nopreempt)
LEXT(CleanPoC_DcacheRegion_Force_nopreempt_nohid)
	b		EXT(CleanPoC_DcacheRegion_internal)
EOF
grep -q 'globl EXT(CleanPoC_DcacheRegion_Force_nopreempt_nohid)' "$caches" || { echo "fix-xcode16: cache clean stubs missing"; exit 1; }
echo "fix-xcode16: added CleanPoC_DcacheRegion_Force_nopreempt[_nohid], ml_enable_monitor"

# 11. Boot breadcrumbs for the Redmi 12 ("fire") bring-up. Each DF_MARK paints a black band on the
#     visible scanout buffer: OVL layer 3 (physical 0x7ce6a000, pitch 4320), which sits on top of
#     layer 0 (0x7c430000) and hides it, as measured on the phone. So the furthest
#     stage reached is visible without a UART. MMU-off stages only (physical address). Uses x16/x17 and
#     cbnz (no flags), unique labels via \@. Drop this step once XNU has a real console.
start_s="$src/osfmk/arm64/start.s"
perl -0pi -e 's|(#include <arm64/exception_asm.h>\n)|$1
/* fix-xcode16: DF_MARK n - bright band at rows 1300+60n..+40 of fire OVL layer 3 (MMU off only).
 * Pixel value = low 32 bits of its own address (0x7ce6xxxx -> pink/red), visible on the dark blue
 * console background; black was too close to it to read in photos. */
.macro DF_MARK n
	ldr		x16, =(0x7ce6a000 + (1300 + (\\n * 60)) * 4320)
	mov		x17, #((40 * 4320) / 4)
df_mark_loop\\\@:
	str		w16, [x16]		/* no writeback form: base==source is UNPREDICTABLE */
	add		x16, x16, #4
	sub		x17, x17, #1
	cbnz	x17, df_mark_loop\\\@
	dsb		sy
.endmacro
|' "$start_s"
perl -pi -e '
  $in = 1 if /^LEXT\(start_first_cpu\)/;
  if ($in && !$m0 && /^\s*msr\s+DAIFSet, #\(DAIFSC_ALL\)/) { $_ .= "\tDF_MARK 0\n"; $m0 = 1; }
  if ($in && !$m1 && /^\s*ldr\s+x26, \[x20, BA_BOOT_FLAGS\]/) { $_ .= "\tDF_MARK 1\n"; $m1 = 1; }
  if ($in && !$m2 && /^\s*b\s+common_start\s*$/) { $_ = "\tDF_MARK 2\n$_"; $m2 = 1; }
  if (!$m3 && /^\s*MOV64\s+x0, SCTLR_EL1_DEFAULT/) { $_ = "\tDF_MARK 3\n$_"; $m3 = 1; }
' "$start_s"
test "$(grep -c '^	DF_MARK [0-3]$' "$start_s")" -eq 4 || { echo "fix-xcode16: expected 4 DF_MARKs in start.s"; grep -n DF_MARK "$start_s"; exit 1; }
grep -q '^\.macro DF_MARK n' "$start_s" || { echo "fix-xcode16: DF_MARK macro missing"; exit 1; }
echo "fix-xcode16: inserted 4 boot breadcrumbs (DF_MARK) in start.s"

# 12. Post-MMU breadcrumbs (fire showed all 4 MMU-off bands, then nothing).
#     a. After the V=P bootstrap mapping is built, x2 points at its (single, 16K granule: one L1 entry
#        covers 64 GB) L2 table. Add one 32 MB block V=P mapping 0x7c000000, which holds OVL layers
#        0 and 3. Calling create_bootstrap_mapping again would allocate a new L2 and replace the L1
#        entry, dropping the kernel's own mapping. Scratch: x16, x17, x6 (x6 is dead here).
#     b. DF_MARK_C: same band as DF_MARK, then clean it to PoC (caches are on after SCTLR.M/C).
perl -0pi -e 's|(\tcreate_bootstrap_mapping x0,  x4,  x5, x1, x2, x6, x10, x11, x12, x13\n)|$1\t/* fix-xcode16: V=P 32MB block for the fire framebuffer (post-MMU DF_MARK) */\n\tMOV64\tx16, 0x7c000000\n\tand\t\tx17, x16, #(ARM_TT_L2_INDEX_MASK)\n\tlsr\t\tx17, x17, #(ARM_TT_L2_SHIFT)\n\tlsl\t\tx17, x17, #(TTE_SHIFT)\n\tadd\t\tx17, x2, x17\n\tmov\t\tx6, #(ARM_TTE_BOOT_BLOCK)\n\torr\t\tx6, x6, x16\n\tstr\t\tx6, [x17]\n|' "$start_s"
grep -q 'V=P 32MB block for the fire framebuffer' "$start_s" || { echo "fix-xcode16: fb V=P block not inserted"; exit 1; }
perl -0pi -e 's|(\.macro DF_MARK n\n.*?\.endmacro\n)|$1
/* fix-xcode16: DF_MARK_C n - DF_MARK for MMU-on code (V=P fb block): clean the band to PoC */
.macro DF_MARK_C n
	DF_MARK \\n
	ldr		x16, =(0x7ce6a000 + (1300 + (\\n * 60)) * 4320)
	mov		x17, #((40 * 4320) / 64)
df_markc_loop\\\@:
	dc		civac, x16
	add		x16, x16, #64
	sub		x17, x17, #1
	cbnz	x17, df_markc_loop\\\@
	dsb		sy
.endmacro
|s' "$start_s"
perl -0pi -e 's|(\tMSR_SCTLR_EL1_X0\n\tisb\t\tsy\n)|$1\tDF_MARK_C 4\n|' "$start_s"
grep -q '^	DF_MARK_C 4$' "$start_s" || { echo "fix-xcode16: DF_MARK_C 4 not inserted"; grep -n -A2 'MSR_SCTLR_EL1_X0' "$start_s"; exit 1; }

#     c. C breadcrumbs in arm_init() (TTBR0 still holds the V=P tables until arm_vm_init()).
cat >> "$src/osfmk/arm64/amcc_rorgn_common.c" <<'EOF'

/* The framebuffer is first reached through the V=P block (TTBR0). Once a user task runs, TTBR0 holds
 * that task's tables and the V=P address is gone. initialize_screen() (video_console.c) io_maps the
 * same framebuffer into the kernel (TTBR1) and stores that address here; df_mark() MUST use df_fbva
 * so panic_trap_to_debugger() -> df_mark(13) does not double-fault on unmapped TTBR0 0x7ce6a000! */
volatile uint32_t *df_fbva = (volatile uint32_t *)(uintptr_t)0x7ce6a000ULL;

/* fire bring-up breadcrumb for C code (uses df_fbva: V=P before initialize_screen, TTBR1 after). */
void df_mark(int n);
void
df_mark(int n)
{
	/* the V=P tables get rebuilt in arm_vm_init: drop any stale TLB entry for the framebuffer block */
	__asm__ volatile ("dsb ishst; tlbi vmalle1; dsb ish; isb" ::: "memory");
	volatile uint32_t *p = df_fbva + (1300ULL + (uint64_t)n * 60) * (4320 / 4);
	for (int i = 0; i < (40 * 4320) / 4; i++) {
		p[i] = (uint32_t)(uintptr_t)&p[i];
	}
	for (uintptr_t a = (uintptr_t)p; a < (uintptr_t)p + 40 * 4320; a += 64) {
		__asm__ volatile ("dc civac, %0" :: "r"(a) : "memory");
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}

#include "df_font8x8.h"
/* MT6768 TOPRGU watchdog, armed (31 s) by the heartbeat loader; mapped next to the framebuffer in
 * initialize_screen(). Restarted on every console line: silence for 31 s (hang, panic) reboots. */
volatile uint32_t *df_wdt;
int df_irq_verbose;   /* >0: log each of the next N IRQs to pstore (set when PID 1 first traps) */

/* Console log into the Android ramoops console zone, so the next Android boot (slot a, after the
 * watchdog reset) shows it as /sys/fs/pstore/console-ramoops-0. Stock params (/sys/module/ramoops):
 * mem 0x4d010000 +0xe0000, record 4K, console 256K, ftrace 4K, pmsg 64K, ecc 0 -> dmesg zones take
 * 0xe0000-0x40000-0x1000-0x10000 = 0x8f000, so the console zone is at 0x4d09f000. It lies above the
 * 128 MB XNU manages. Layout = Linux struct persistent_ram_buffer { u32 sig; u32 start; u32 size; data }. */
#define DF_PS_PA    0x4d09f000UL
#define DF_PS_ZONE  0x40000U
#define DF_PS_DATA  (DF_PS_ZONE - 12U)
extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
static volatile uint8_t *df_ps;
static char df_ps_early[65536];      /* log written before the zone is mapped */
static unsigned df_ps_early_n;
static void
df_ps_put(char c)
{
	if (!df_ps) {
		if (df_ps_early_n < sizeof(df_ps_early)) {
			df_ps_early[df_ps_early_n++] = c;
		}
		return;
	}
	/* start/size live in the kernel and are re-stored every byte: the in-RAM header stopped advancing
	 * at 10140 bytes (right after USB soft-connect) while XNU kept logging, so never read it back. */
	static uint32_t start, size;
	volatile uint32_t *h = (volatile uint32_t *)df_ps;
	df_ps[12 + start] = (uint8_t)c;
	/* ml_io_map gives a cacheable mapping here (the screen code needs dc civac too): without a clean to
	 * PoC the log sat in the CPU cache and a key-combo reset lost everything after ~10 KB. */
	__asm__ volatile ("dc civac, %0" :: "r"((uintptr_t)&df_ps[12 + start]) : "memory");
	start = (start + 1) % DF_PS_DATA;
	size = size < DF_PS_DATA ? size + 1 : size;
	h[0] = 0x43474244;
	h[1] = start;
	h[2] = size;
	__asm__ volatile ("dc civac, %0\n\tdsb sy" :: "r"((uintptr_t)h) : "memory");
}
static void
df_ps_puts(const char *s)
{
	while (*s) {
		df_ps_put(*s++);
	}
}
/* printf-free trace into pstore, safe with any lock held or IRQs masked. */
void df_trace(const char *s);
void
df_trace(const char *s)
{
	df_ps_puts(s);
	df_ps_put('\n');
}
/* The early ml_io_map from initialize_screen stops reaching DRAM around load_init_program (pstore always
 * ended at 10140 bytes while the screen kept logging). Map the zone again from a late, normal context
 * (PID 1's first syscall) and keep writing; start/size live in df_ps_put, so the log continues. */
void df_ps_reattach(void);
void
df_ps_reattach(void)
{
	static int done;
	if (done++) {
		return;
	}
	volatile uint8_t *p = (volatile uint8_t *)ml_io_map(DF_PS_PA, DF_PS_ZONE);
	if (p) {
		df_ps = p;
		df_ps_puts("\n==== fire pstore reattached ====\n");
	}
}
/* fire diag: pstore header as XNU sees it (no printf in this file: hex by hand, straight into pstore) */
void df_ps_hdr(void);
void
df_ps_hdr(void)
{
	char b[64] = "fire pstore hdr start 0x00000000 size 0x00000000\n";
	if (!df_ps) {
		return;
	}
	volatile uint32_t *h = (volatile uint32_t *)df_ps;
	uint32_t v[2] = { h[1], h[2] };   /* read back right after df_ps_put stored them: shows whether the page still holds writes */
	for (int k = 0; k < 2; k++) {
		for (int i = 0; i < 8; i++) {
			b[24 + k * 16 + i] = "0123456789abcdef"[(v[k] >> (28 - 4 * i)) & 0xf];
		}
	}
	df_ps_puts(b);
}
/* Called from initialize_screen() once kmem can io_map. Device memory: writes reach DRAM directly. */
void df_ps_attach(void);
void
df_ps_attach(void)
{
	if (df_ps) {
		return;
	}
	volatile uint8_t *p = (volatile uint8_t *)ml_io_map(DF_PS_PA, DF_PS_ZONE);
	if (!p) {
		return;
	}
	volatile uint32_t *h = (volatile uint32_t *)p;
	h[0] = 0x43474244;   /* PERSISTENT_RAM_SIG "DBGC" */
	h[1] = 0;
	h[2] = 0;
	df_ps = p;
	df_ps_puts("==== DarwinFire XNU console (written by XNU, read back by Android pstore) ====\n");
	for (unsigned i = 0; i < df_ps_early_n; i++) {
		df_ps_put(df_ps_early[i]);
	}
}

/* fire bring-up: print a panic/fault string on L3 (above df_mark(13) bar) AND flush over COM6 USB. */
void df_usb_putc(char c);
void df_puts(const char *s, unsigned long caller);
void
df_puts(const char *s, unsigned long caller)
{
	__asm__ volatile ("dsb ishst; tlbi vmalle1; dsb ish; isb" ::: "memory");
	volatile uint32_t *fb = df_fbva;
	/* 1x 8x8 font, 9px lines: 135 cols x 50 rows at y=1600..2060 (above df_mark(13) at y=2080..2120) */
	const unsigned pitch = 4320 / 4, top = 1600, bottom = 2060, cols = 1080 / 8;
	char hex[26] = "caller 0x";
	for (int i = 0; i < 16; i++) {
		hex[9 + i] = "0123456789abcdef"[(caller >> (60 - 4 * i)) & 0xf];
	}
	hex[25] = 0;
	df_ps_puts("\n");
	df_ps_puts(s);
	df_ps_puts("\n");
	df_ps_puts(hex);
	df_ps_puts("\n");
	for (unsigned y = top; y < bottom; y++) {
		for (unsigned x = 0; x < 1080; x++) {
			fb[y * pitch + x] = 0xff300000;   /* dark red banner so any panic is impossible to miss */
		}
	}
	unsigned col = 0, row = 0;
	for (int pass = 0; pass < 2; pass++) {
		for (const char *c = pass ? hex : s; *c && top + (row + 1) * 9 < bottom; c++) {
			if (*c == '\n' || col == cols) { col = 0; row++; if (*c == '\n') continue; }
			unsigned ch = (*c == '\t') ? ' ' : (*c < 0x20 || *c > 0x7e) ? '?' : (unsigned)*c;
			for (int fy = 0; fy < 8; fy++) {
				uint8_t bits = font8x8[ch - 0x20][fy];
				for (int fx = 0; fx < 8; fx++) {
					if (bits & (1 << fx)) {
						fb[(top + row * 9 + fy) * pitch + col * 8 + fx] = 0xffffffff;
					}
				}
			}
			col++;
		}
		col = 0; row++;
	}
	for (uintptr_t a = (uintptr_t)&fb[top * pitch]; a < (uintptr_t)&fb[bottom * pitch]; a += 64) {
		__asm__ volatile ("dc civac, %0" :: "r"(a) : "memory");
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	const char *pfx = "\r\n*** DF_PUTS ***\r\n";
	for (const char *p = pfx; *p; p++) { df_usb_putc(*p); }
	for (const char *p = s; *p; p++) { if (*p == '\n') df_usb_putc('\r'); df_usb_putc(*p); }
	df_usb_putc('\r'); df_usb_putc('\n');
	for (const char *p = hex; *p; p++) { df_usb_putc(*p); }
	df_usb_putc('\r'); df_usb_putc('\n');
}
void df_fault_dump(const char *tag, uint32_t esr, uint64_t far, uint64_t pc, uint64_t lr);
void
df_fault_dump(const char *tag, uint32_t esr, uint64_t far, uint64_t pc, uint64_t lr)
{
	char buf[160];
	int o = 0;
	while (*tag && o < 32) { buf[o++] = *tag++; }
	const char *lbl[4] = { " esr=", " far=", " pc=", " lr=" };
	uint64_t val[4] = { (uint64_t)esr, far, pc, lr };
	for (int k = 0; k < 4; k++) {
		for (const char *p = lbl[k]; *p; p++) { buf[o++] = *p; }
		for (int sh = 60; sh >= 0; sh -= 4) { buf[o++] = "0123456789abcdef"[(val[k] >> sh) & 15]; }
	}
	buf[o] = 0;
	df_puts(buf, (unsigned long)pc);
}

/*
 * fire bring-up: mirror every console_write() (all kernel printf output) to the L3 layer as text,
 * rows 60..2400 (covers the heartbeat text; a panic draws over it). 135 cols x 260 lines, wraps to the top.
 * shortcut: no lock, no scrolling; fine on one CPU during bring-up, replace with a real fb console later.
 */
static unsigned df_con_row, df_con_col;
static uint64_t df_irq_count;   /* tentative definition; the IRQ status code below owns it */
void df_usb_putc(char c);       /* USB CDC-ACM console (df_usb.c, appended below) */
static void
df_con_glyph(volatile uint32_t *fb, char c, uint32_t color)
{
	const unsigned pitch = 4320 / 4, top = 60;   /* full height: 60 (below the camera hole) .. 2400 */
	unsigned ch = (c == '\t') ? ' ' : (c < 0x20 || c > 0x7e) ? '?' : (unsigned)c;
	for (int fy = 0; fy < 16; fy++) {   /* 2x scaled 8x8 font: 16x18 cells, readable in photos */
		uint8_t bits = font8x8[ch - 0x20][fy / 2];
		volatile uint32_t *px = &fb[(top + df_con_row * 18 + fy) * pitch + df_con_col * 16];
		for (int fx = 0; fx < 16; fx++) {
			px[fx] = (bits & (1 << (fx / 2))) ? color : 0xff000000;
		}
		__asm__ volatile ("dc civac, %0" :: "r"((uintptr_t)px) : "memory");
		__asm__ volatile ("dc civac, %0" :: "r"((uintptr_t)(px + 15)) : "memory");
	}
	df_con_col++;
}
/* finished line: redraw red if it reports a failure, green if it reports success (user request) */
static char df_ln[136];
static unsigned df_ln_n, df_ln_c0;
static int
df_ln_has(const char *w)
{
	for (unsigned i = 0; i < df_ln_n; i++) {
		unsigned k = 0;
		while (w[k] && i + k < df_ln_n && df_ln[i + k] == w[k]) {
			k++;
		}
		if (!w[k]) {
			return 1;
		}
	}
	return 0;
}
static void
df_ln_recolor(volatile uint32_t *fb)
{
	int bad = df_ln_has("fail") || df_ln_has("Fail") || df_ln_has("error") || df_ln_has("Error") || df_ln_has("panic") || df_ln_has("abort") || df_ln_has("denied");
	for (char d = '1'; d <= '9' && !bad; d++) {
		char w[6] = { 'e', 'r', 'r', ' ', d, 0 };
		bad = df_ln_has(w);
	}
	int good = !bad && (df_ln_has("err 0") || df_ln_has(" OK") || df_ln_has("success") || df_ln_has("hello"));
	if (bad || good) {
		unsigned col = df_con_col;
		df_con_col = df_ln_c0;
		for (unsigned i = 0; i < df_ln_n; i++) {
			df_con_glyph(fb, df_ln[i], bad ? 0xffff4040 : 0xff40ff40);
		}
		df_con_col = col;
	}
	df_ln_n = 0;
}
/* USB serial filter, per line: the first 6 chars decide whether a line is kernel debug output (dropped
 * from COM6, still drawn on the LCD) or shell/tty output (passed through). */
static char df_ub[8];
static int df_ub_n, df_ub_st;   /* st: 0 = collecting the line prefix, 1 = pass, 2 = drop */
static void
df_usb_raw(char c)
{
	if (c == '\n') {
		df_usb_putc('\r');      /* terminals want CRLF */
	}
	df_usb_putc(c);
}
static int
df_ub_is_debug(void)
{
	static const char *const pre[] = { "fire ", "fire:", "hfsw ", "kev ch", "HANG", "emmc", "sc ", "com.ap", "  fff", " fr", 0 };
	for (int i = 0; pre[i]; i++) {
		int k = 0;
		while (pre[i][k] && k < df_ub_n && df_ub[k] == pre[i][k]) {
			k++;
		}
		if (!pre[i][k] || (k == df_ub_n && df_ub[df_ub_n - 1] != '\n' && 0)) {
			return 1;
		}
	}
	return 0;
}
static void
df_usb_line(char c)
{
	if (df_ub_st == 1) {
		df_usb_raw(c);
	} else if (df_ub_st == 0) {
		df_ub[df_ub_n++] = c;
		if (c == '\n' || df_ub_n == 6) {
			if (df_ub_is_debug()) {
				df_ub_st = 2;
			} else {
				for (int i = 0; i < df_ub_n; i++) {
					df_usb_raw(df_ub[i]);
				}
				df_ub_st = 1;
			}
			df_ub_n = 0;
		}
	}
	if (c == '\n') {
		df_ub_st = 0;
		df_ub_n = 0;
	}
}
void df_cons_write(const char *s, int n);
int df_gui_active = 0;
volatile int df_panic_mode = 0;
static uint64_t df_cons_last;
void
df_cons_write(const char *s, int n)
{
	__asm__ volatile ("mrs %0, CNTVCT_EL0" : "=r"(df_cons_last));
	volatile uint32_t *fb = df_fbva;
	const unsigned pitch = 4320 / 4, top = 60, rows = (2400 - 60) / 18, cols = 1080 / 16;   /* 130 lines x 67 cols, 2x font */
	if (df_wdt) {
		df_wdt[0x08 / 4] = 0x1971;   /* WDT_RST reload */
	}
	if (((uintptr_t)fb >> 48) == 0) {
		__asm__ volatile ("dsb ishst; tlbi vmalle1; dsb ish; isb" ::: "memory");
	}
	for (int i = 0; i < n; i++) {
		char c = s[i];
		df_ps_put(c);
		df_usb_line(c);   /* COM6 gets the shell, not the kernel debug lines (LCD keeps everything) */
		if (df_gui_active && !df_panic_mode) {
			continue;   /* keep Apple boot logo & iOS GUI 100% clean; only real kernel panic draws on LCD */
		}
		if (c == '\n' || df_con_col == cols) {
			df_ln_recolor(fb);
			df_con_col = 0;
			df_con_row = (df_con_row + 1) % rows;
			for (unsigned y = 0; y < 18; y++) {          /* clear the new line */
				volatile uint32_t *line = &fb[(top + df_con_row * 18 + y) * pitch];
				for (unsigned x = 0; x < 1080; x++) {
					line[x] = 0xff000000;
				}
				for (uintptr_t a = (uintptr_t)line; a < (uintptr_t)(line + 1080); a += 64) {
					__asm__ volatile ("dc civac, %0" :: "r"(a) : "memory");
				}
			}
			{   /* cyan bar under the newest line: shows where the wrapped log ends */
				volatile uint32_t *bar = &fb[(top + ((df_con_row + 1) % rows) * 18) * pitch];
				for (unsigned x = 0; x < 1080; x++) {
					bar[x] = 0xff00ffff;
				}
				for (uintptr_t a = (uintptr_t)bar; a < (uintptr_t)(bar + 1080); a += 64) {
					__asm__ volatile ("dc civac, %0" :: "r"(a) : "memory");
				}
			}
			/* yellow IRQ count at the start of each line: shows when the timer IRQs stop */
			char d[20];
			int t = 0;
			uint64_t v = df_irq_count;
			do { d[t++] = (char)('0' + v % 10); v /= 10; } while (v);
			while (t) {
				df_con_glyph(fb, d[--t], 0xffffff00);
			}
			df_con_glyph(fb, ' ', 0xffffff00);
			if (c == '\n') {
				continue;
			}
		}
		if (c == '\r') {
			continue;
		}
		if (df_ln_n == 0) {
			df_ln_c0 = df_con_col;
		}
		if (df_ln_n < sizeof(df_ln)) {
			df_ln[df_ln_n++] = c;
		}
		df_con_glyph(fb, c, 0xffffffff);
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}

/*
 * fire bring-up: IRQ status line at row 1300 (just above the log): total IRQs, last INTID, timer
 * IRQs, CNTV_CTL_EL0. Tells whether the virtual timer interrupt (PPI 27) actually arrives.
 */
uint64_t df_irq_pc, df_irq_lr, df_irq_fp, df_irq_ps;   /* interrupted context, set by sleh_irq for the hang report */
static uint64_t df_irq_count, df_irq_timer, df_irq_done, df_irq_last;
uint32_t df_wq_cnt[5];   /* pid 1 workqueue: creator calls, no req admitted, new threads, create fails, thread runs */
void df_irq_stat(uint32_t id);
void
df_irq_stat(uint32_t id)
{
	char line[128];
	int n = 0;
	/* id 0xffffffff = "handler finished" (called after rtclock_intr + EOI) */
	const char *lbl[6] = { "IRQ n=", " WQ sc=", " noreq=", " new=", " fail=", " run=" };   /* launchd workqueue counters */
	uint64_t ctl, tval;
	__asm__ volatile ("mrs %0, CNTV_CTL_EL0" : "=r"(ctl));
	__asm__ volatile ("mrs %0, CNTV_TVAL_EL0" : "=r"(tval));
	extern int df_gui_active;
	if ((id == 27 || id == 30) && df_cons_last && !df_gui_active) {   /* hang report: pre-GUI only */
		uint64_t df_now, df_frq;
		__asm__ volatile ("mrs %0, CNTVCT_EL0" : "=r"(df_now));
		__asm__ volatile ("mrs %0, CNTFRQ_EL0" : "=r"(df_frq));
		if (df_frq && df_now - df_cons_last > 8 * df_frq) {
			extern uint64_t df_irq_pc, df_irq_lr, df_irq_fp, df_irq_ps;
			extern vm_offset_t vm_kernel_slide;
			uint64_t df_v[5];
			int df_k = 0;
			df_v[df_k++] = df_irq_pc;
			df_v[df_k++] = df_irq_lr;
			df_v[df_k++] = df_irq_ps;
			df_v[df_k++] = (uint64_t)vm_kernel_slide;
			df_v[df_k++] = df_irq_fp;   /* print fp safely without dereferencing unmapped kernel stacks in IRQ! */
			char df_b[24];
			df_cons_write("HANG pc/lr/cpsr/slide/frames:\n", 31);
			for (int df_i = 0; df_i < df_k; df_i++) {   /* no snprintf in this file: hand-made hex */
				int df_l = 0;
				df_b[df_l++] = ' ';
				for (int df_sh = 60; df_sh >= 0; df_sh -= 4) {
					df_b[df_l++] = "0123456789abcdef"[(df_v[df_i] >> df_sh) & 15];
				}
				df_b[df_l++] = '\n';
				df_cons_write(df_b, df_l);
			}
		}
	}
	if (id == 27 || id == 30) {
		extern volatile uint64_t dfu_last_poll_cnt;
		extern void dfu_poll_irq(void);
		static uint64_t df_gui_hang_last;
		uint64_t df_now, df_frq;
		__asm__ volatile ("mrs %0, CNTVCT_EL0" : "=r"(df_now));
		__asm__ volatile ("mrs %0, CNTFRQ_EL0" : "=r"(df_frq));
		if (df_frq && dfu_last_poll_cnt && df_now - dfu_last_poll_cnt > 2 * df_frq) {
			dfu_poll_irq();
			if (df_now - df_gui_hang_last > 3 * df_frq) {
				extern uint64_t df_irq_pc, df_irq_lr, df_irq_ps;
				df_gui_hang_last = df_now;
				char gh[96];
				int gl = 0;
				const char *hdr = "GUIHANG pc=";
				while (*hdr) gh[gl++] = *hdr++;
				for (int sh = 60; sh >= 0; sh -= 4) gh[gl++] = "0123456789abcdef"[(df_irq_pc >> sh) & 15];
				hdr = " lr=";
				while (*hdr) gh[gl++] = *hdr++;
				for (int sh = 60; sh >= 0; sh -= 4) gh[gl++] = "0123456789abcdef"[(df_irq_lr >> sh) & 15];
				hdr = " ps=";
				while (*hdr) gh[gl++] = *hdr++;
				for (int sh = 60; sh >= 0; sh -= 4) gh[gl++] = "0123456789abcdef"[(df_irq_ps >> sh) & 15];
				gh[gl++] = '\n';
				df_cons_write(gh, gl);
			}
		}
	}
	if (id == 0xffffffffu) {
		df_irq_done++;
	} else {
		df_irq_count++;
		df_irq_last = id;
		if (id == 27 || id == 30) {
			df_irq_timer++;
		}
		extern int df_irq_verbose;
		if ((df_irq_count & 63) == 1 || (df_irq_verbose > 0 && df_irq_verbose-- > 0)) {   /* pstore: no printf in IRQ */
			char b[24];
			int t = 0;
			uint64_t v = df_irq_count;
			df_ps_puts("fire irq n=");
			do { b[t++] = (char)('0' + v % 10); v /= 10; } while (v);
			while (t) {
				df_ps_put(b[--t]);
			}
			df_ps_puts(id == 27 || id == 30 ? " timer\n" : " other id=");
			if (!(id == 27 || id == 30)) {
				v = id;
				do { b[t++] = (char)('0' + v % 10); v /= 10; } while (v);
				while (t) {
					df_ps_put(b[--t]);
				}
				df_ps_put('\n');
			}
		}
	}
	int32_t stval = (int32_t)(uint32_t)tval;   /* signed: negative = already expired */
	(void)stval; (void)ctl;
	if (df_gui_active || id == 0xffffffffu || (df_irq_count & 127) != 1 || !df_fbva) {
		return;   /* keep GUI clean and avoid per-IRQ LCD/TLB overhead */
	}
	extern uint32_t df_wq_cnt[5];
	uint64_t val[6] = { df_irq_count, df_wq_cnt[0], df_wq_cnt[1], df_wq_cnt[2], df_wq_cnt[3], df_wq_cnt[4] };
	for (int k = 0; k < 6; k++) {
		for (const char *p = lbl[k]; *p; p++) {
			line[n++] = *p;
		}
		char tmp[20];
		int t = 0;
		uint64_t v = val[k];
		do { tmp[t++] = (char)('0' + v % 10); v /= 10; } while (v);
		while (t) {
			line[n++] = tmp[--t];
		}
	}
	volatile uint32_t *fb = df_fbva;
	const unsigned pitch = 4320 / 4, y0 = 50;   /* right above the full-height log (top = 60) */
	if (((uintptr_t)fb >> 48) == 0) {
		__asm__ volatile ("dsb ishst; tlbi vmalle1; dsb ish; isb" ::: "memory");
	}
	for (int fy = 0; fy < 8; fy++) {
		volatile uint32_t *row = &fb[(y0 + fy) * pitch];
		for (unsigned x = 0; x < 1080; x++) {
			unsigned col = x / 8;
			unsigned ch = col < (unsigned)n ? (unsigned)line[col] : ' ';
			row[x] = (font8x8[ch - 0x20][fy] & (1 << (x % 8))) ? 0xffffff00 : 0xff000000;
		}
		for (uintptr_t a = (uintptr_t)row; a < (uintptr_t)(row + 1080); a += 64) {
			__asm__ volatile ("dc civac, %0" :: "r"(a) : "memory");
		}
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}
EOF
cp "$(dirname "$0")/font8x8.h" "$src/osfmk/arm64/df_font8x8.h"
cp "$(dirname "$0")/df_ft8720_fw.h" "$src/osfmk/arm64/df_ft8720_fw.h"
#        USB CDC-ACM console on USB0 (polled MUSB device): kernel log + /dev/console over a PC COM port.
cat "$(dirname "$0")/df_usb.c" >> "$src/osfmk/arm64/amcc_rorgn_common.c"
grep -q '^df_usb_start(void)' "$src/osfmk/arm64/amcc_rorgn_common.c" || { echo "fix-xcode16: df_usb.c not appended"; exit 1; }
#        P5: read-only eMMC (MSDC0 PIO); prints the GPT at boot.
cat "$(dirname "$0")/df_emmc.c" >> "$src/osfmk/arm64/amcc_rorgn_common.c"
grep -q '^df_emmc_probe(void)' "$src/osfmk/arm64/amcc_rorgn_common.c" || { echo "fix-xcode16: df_emmc.c not appended"; exit 1; }
#        P8: FocalTech FT8720 touchscreen over MT6768 SPI2 -> Apple IOHIDEventService.
cat "$(dirname "$0")/df_touch.c" >> "$src/osfmk/arm64/amcc_rorgn_common.c"
grep -q '^df_touch_start(void)' "$src/osfmk/arm64/amcc_rorgn_common.c" || { echo "fix-xcode16: df_touch.c not appended"; exit 1; }
#        P9: MT6768 PWRAP/MT6358 PMIC + APMIXEDSYS CPU/GPU PLLs + I2C6 SYV690 charger & battery.
cat "$(dirname "$0")/df_power.c" >> "$src/osfmk/arm64/amcc_rorgn_common.c"
grep -q '^df_power_start(void)' "$src/osfmk/arm64/amcc_rorgn_common.c" || { echo "fix-xcode16: df_power.c not appended"; exit 1; }
cat "$(dirname "$0")/df_mali_blob.h" "$(dirname "$0")/df_mali_blob_solid.h" "$(dirname "$0")/df_mali_blob_fc.h" "$(dirname "$0")/df_mali_blob_tex64.h" "$(dirname "$0")/df_mali_g2_blob.h" "$(dirname "$0")/df_mali.c" >> "$src/osfmk/arm64/amcc_rorgn_common.c"   # Mali probe + GPU compositor + G1/G2 (COM6 Ctrl-P)
grep -q '^df_mali_probe(void)' "$src/osfmk/arm64/amcc_rorgn_common.c" || { echo "fix-xcode16: df_mali.c not appended"; exit 1; }
cat "$(dirname "$0")/df_emmc_dev.c" >> "$src/bsd/dev/memdev.c"
grep -q '^df_emmc_devinit(void)' "$src/bsd/dev/memdev.c" || { echo "fix-xcode16: df_emmc_dev.c not appended"; exit 1; }
#        P6: HFS+ root straight from the eMMC "super" partition (read-only block device, df_emmc_dev.c).
#        setconf asks df_emmc_rootdev() after IOFindBSDRoot; with no HFS+ on super it returns NODEV and
#        the rd=md0 RAMDisk stays root, so a bad or missing image still boots to fire_sh.
perl -0pi -e 's|(strlcpy\(rootdevice, "sd0a", sizeof\(rootdevice\)\);\n\t\tflags = 0;\n\t\}\n)|$1\t{ /* fix-xcode16 P6: HFS+ root on eMMC super */\n\t\textern dev_t df_emmc_rootdev(void);\n\t\tdev_t df_root = df_emmc_rootdev();\n\t\tif (df_root != NODEV) {\n\t\t\trootdev = df_root;\n\t\t\tstrlcpy(rootdevice, "emmc_super", sizeof(rootdevice));\n\t\t\tflags = 0;\n\t\t}\n\t}\n|' "$src/bsd/kern/bsd_init.c"
grep -q 'P6: HFS+ root on eMMC super' "$src/bsd/kern/bsd_init.c" || { echo "fix-xcode16: setconf eMMC root hook missing"; grep -n -A12 '^setconf' "$src/bsd/kern/bsd_init.c"; exit 1; }
#        P6: PID 1 is the dynamic /sbin/launchd (loaded through /usr/lib/dyld); if it is missing or its exec
#        fails, fall back to the static /sbin/fire_init so the console shell still comes up.
perl -0pi -e 's|(\t"/sbin/launchd",\n)(\};)|$1\t"/sbin/fire_init", /* fix-xcode16 P6: static fallback */\n$2|' "$src/bsd/kern/kern_exec.c"
grep -q 'P6: static fallback' "$src/bsd/kern/kern_exec.c" || { echo "fix-xcode16: init_programs fallback missing"; exit 1; }
#        P6: Always log exact errno when init program exec fails (even ENOENT), and allow iOS platform binaries natively.
perl -pi -e 's|else if \(error != ENOENT\) \{|else {|' "$src/bsd/kern/kern_exec.c"
perl -pi -e 's|assert\(vm_map_is_alien\(map\)\);|/* fix-xcode16: allow native iOS userland without alien map */|' "$src/bsd/kern/kern_exec.c"
#        kmputc dropped every 1-byte console write (single digits, tty echo): always pass it on.
km_c="$src/bsd/dev/arm/km.c"
perl -0pi -e 's|(\nkmputc\(__unused dev_t dev, char c\)\n\{\n)\tif \(!disableConsoleOutput && initialized\) \{|$1\tif (1) { /* fix-xcode16: fire has no other console, never drop 1-byte writes */|' "$km_c"
grep -q 'never drop 1-byte writes' "$km_c" || { echo "fix-xcode16: kmputc not patched"; grep -n -A4 '^kmputc' "$km_c"; exit 1; }
#        Fire now hangs silently after IOKit started (likely waiting for a root device): mirror all
#        console output to the screen so the kernel log is readable.
sc_c="$src/osfmk/console/serial_console.c"
perl -0pi -e 's|^|extern void df_cons_write(const char *, int); /* fix-xcode16: fire on-screen log */\n|; s|(\nconsole_write\(char \*str, int size\)\n\{\n\tassert\(str != NULL\);\n)|$1\tdf_cons_write(str, size); /* fix-xcode16 */\n\tif (size >= 0) { return; } /* fix-xcode16 (no unreachable-code warning): fire has no console device; the ring flush blocked PID 1 (printf never returned) */\n|' "$sc_c"
grep -q 'df_cons_write(str, size); /\* fix-xcode16' "$sc_c" || { echo "fix-xcode16: console_write hook missing"; exit 1; }
arm_init="$src/osfmk/arm/arm_init.c"
perl -0pi -e 's|^|extern void df_mark(int); /* fix-xcode16: fire bring-up breadcrumbs */\n|' "$arm_init"
perl -pi -e '
  if (!$a && /^\tPE_init_platform\(FALSE, args\);/) { $_ = "\tdf_mark(5);\n$_\tdf_mark(6);\n"; $a = 1; }
  elsif (!$b && /^\tml_parse_cpu_topology\(\);/) { $_ .= "\tdf_mark(7);\n"; $b = 1; }
  elsif (!$c && /^\tarm_vm_init\(xmaxmem, args\);/) { $_ = "\tdf_mark(8);\n$_"; $c = 1; }
' "$arm_init"
test "$(grep -c 'df_mark([5-8]);' "$arm_init")" -eq 4 || { echo "fix-xcode16: expected 4 df_mark calls in arm_init.c"; grep -n df_mark "$arm_init"; exit 1; }
echo "fix-xcode16: post-MMU breadcrumbs: V=P fb block, DF_MARK_C 4, df_mark 5-8 in arm_init"

#     d. On fire XNU got through arm_vm_init's entry (9 bands). arm_vm_init then drops the bootstrap
#        V=P tables (TTBR0 <- invalid_ttep), which removes the framebuffer mapping the breadcrumbs use.
#        Bring-up only: keep TTBR0 on the bootstrap tables (no user space exists yet) and add
#        breadcrumbs 9-12 after arm_vm_init, PE_init_printf, PE_init_platform(TRUE), before machine_startup.
arm_vm_init_c="$src/osfmk/arm64/arm_vm_init.c"
perl -0pi -e 's|\tset_mmu_ttb\(invalid_ttep & TTBR_BADDR_MASK\);\n|\t/* fix-xcode16: fire bring-up keeps the bootstrap V=P tables in TTBR0 for df_mark */\n|' "$arm_vm_init_c"
grep -q 'fire bring-up keeps the bootstrap V=P tables' "$arm_vm_init_c" || { echo "fix-xcode16: TTBR0 keep not applied"; exit 1; }
#        arm_replace_identity_map() bzero()s the bootstrap V=P L2 table (keeping one code page), which
#        also erases the framebuffer block, so every df_mark after it faulted. Put the block back into
#        the rebuilt L2 (fb 0x7c000000 shares the kernel's L1 entry, index 0).
perl -0pi -e 's#(\t\*tte2 = ARM_TTE_BOOT_TABLE \| \(l3_ptp_phys & ARM_TTE_TABLE_MASK\);\n)#$1\tl2_ptp_virt[L2_TABLE_INDEX(0x7c000000ULL)] = ARM_TTE_BOOT_BLOCK | 0x7c000000ULL; /* fix-xcode16: fire fb for df_mark */\n#' "$arm_vm_init_c"
grep -q '^	\*tte2 = ARM_TTE_BOOT_TABLE | (l3_ptp_phys & ARM_TTE_TABLE_MASK);$' "$arm_vm_init_c" || { echo "fix-xcode16: tte2 line damaged"; exit 1; }
grep -q '^	l2_ptp_virt\[L2_TABLE_INDEX(0x7c000000ULL)\] = ARM_TTE_BOOT_BLOCK | 0x7c000000ULL;' "$arm_vm_init_c" || { echo "fix-xcode16: fb block not restored in arm_replace_identity_map"; exit 1; }
#        Upstream VMAPPLE (ARM_LARGE_MEMORY && !XNU_MONITOR) bug: arm_vm_physmap_slide() shifts
#        ptov_table[] entries up by up to 32 MB each for L2 block alignment, pushing the top of
#        physmap past physmap_base + real_phys_size -> copy_validate() panics with "kaddr not in kernel"!
perl -0pi -e 's|(static_memory_end = phystokv\(args->topOfKernelData\);\n\tphysmap_end = physmap_base \+ real_phys_size);|$1 + (PTOV_TABLE_SIZE * ARM_TT_TWIG_SIZE); /* fix-xcode16: arm_vm_physmap_slide L2 alignment padding */|' "$arm_vm_init_c"
grep -q 'arm_vm_physmap_slide L2 alignment padding' "$arm_vm_init_c" || { echo "fix-xcode16: physmap_end padding patch failed"; exit 1; }
#        (Breadcrumbs 13-18 inside arm_vm_init all showed on fire once /chosen random-seed was added;
#        removed, their screen rows are reused below.)
#        Fire progress so far: everything through kernel_startup_initialize_upto(STARTUP_SUB_KPRINTF)
#        (19 bands). Next stretch: console creation, printf, interrupts. The screen fits 19 bands, so
#        marks 10-13 now follow PE_create_console, PE_init_printf, PE_init_platform(TRUE) and precede
#        machine_startup.
perl -pi -e '
  if (!$d && /^\tarm_vm_init\(xmaxmem, args\);/) { $_ .= "\tdf_mark(9);\n"; $d = 1; }
  elsif (!$e && /^\tPE_create_console\(\);/) { $_ .= "\tdf_mark(10);\n"; $e = 1; }
' "$arm_init"
test "$(grep -c 'df_mark(\(9\|10\));' "$arm_init")" -eq 2 || { echo "fix-xcode16: expected df_mark 9-10 in arm_init.c"; grep -n df_mark "$arm_init"; exit 1; }
#        Fire stopped inside PE_create_console (10 bands). Marks 11-13 go inside initialize_screen:
#        after the framebuffer io_map, after gc_initialize, after the op switch.
vc_c="$(dirname "$arm_init")/../console/video_console.c"
perl -0pi -e 's|^|extern void df_mark(int); /* fix-xcode16: fire bring-up breadcrumbs */\n|' "$vc_c"
perl -pi -e '
  if (!$a && /^\s+new_vinfo\.v_physaddr, new_vinfo\.v_width.*BRINGUP/) { $_ .= "\t\t\tdf_mark(11);\n"; $a = 1; }
  elsif (!$b && /^\t+newVideoVirt = ml_io_map_unmappable\(/) { $_ .= "\t\t\t\tdf_mark(12);\n\t\t\t\tif (newVideoVirt && new_vinfo.v_physaddr == 0x7ce6a000) { extern volatile uint32_t *df_fbva; df_fbva = (volatile uint32_t *)newVideoVirt; extern volatile uint32_t *df_wdt; df_wdt = (volatile uint32_t *)ml_io_map(0x10007000, 0x4000); extern void df_ps_attach(void); df_ps_attach(); } /* fix-xcode16: fire log uses this kernel mapping */\n"; $b = 1; }
' "$vc_c"
grep -q 'fire log uses this kernel mapping' "$vc_c" || { echo "fix-xcode16: df_fbva hook missing in video_console.c"; exit 1; }
test "$(grep -c 'df_mark(1[1-2]);' "$vc_c")" -eq 2 || { echo "fix-xcode16: expected df_mark 11-12 in video_console.c"; grep -n df_mark "$vc_c"; exit 1; }
#        11 bands: hang inside ml_io_map_unmappable. Mark 13 = any panic (panic_trap_to_debugger entry),
#        to tell a silent panic from a real hang.
#        Bands 11 + 13 (panic): pmap_map_bd "no PTE" for the early framebuffer io_map -- arm_vm_init's
#        pre-built L3 tables past dynamic_memory_begin ran out. Pre-build 64MB more.
#        The panic printer showed the real cause: "Undefined kernel instruction" on tlbi rvale1is.
#        Range TLBI is ARMv8.4; the Cortex-A55 is v8.2. VMAPPLE.h turns it on unconditionally.
perl -pi -e 's|^#define __ARM_RANGE_TLBI__\s+1$|/* fix-xcode16: Cortex-A55 (v8.2) has no range TLBI */|' "$src/pexpert/pexpert/arm64/VMAPPLE.h"
! grep -q '__ARM_RANGE_TLBI__' "$src/pexpert/pexpert/arm64/VMAPPLE.h" || { echo "fix-xcode16: range TLBI still on"; exit 1; }
#        pmap_switch's mixed-page-size commpage flush uses range TLBI without the guard: flush the core TLB.
perl -0pi -e 's|\t\tconst uint64_t commpage_shift = cpu_data_ptr->commpage_page_shift;\n\t\tconst uint64_t rtlbi_param = generate_rtlbi_param\([^;]*;\n\t\tflush_core_tlb_allrange_async\(rtlbi_param\);\n|\t\tflush_core_tlb_async(); /* fix-xcode16: no range TLBI on Cortex-A55 */\n|' "$src/osfmk/arm/pmap/pmap.c"
grep -q 'no range TLBI on Cortex-A55' "$src/osfmk/arm/pmap/pmap.c" || { echo "fix-xcode16: commpage flush patch failed"; exit 1; }
#        Next panic: "Undefined kernel instruction" on msr DIT (cswitch.s, under __ARM_ARCH_8_4__).
#        VMAPPLE builds with -march=armv8.5a, so the compiler emits v8.4/8.5-only code; the A55 is v8.2.
perl -pi -e 's|^(MACHINE_FLAGS_ARM64_VMAPPLE = -DARM64_BOARD_CONFIG_VMAPPLE\s+)-march=armv8\.5a|$1-march=armv8.2-a|' "$src/makedefs/MakeInc.def"
grep -q 'BOARD_CONFIG_VMAPPLE *-march=armv8.2-a' "$src/makedefs/MakeInc.def" || { echo "fix-xcode16: VMAPPLE -march not lowered"; grep -n VMAPPLE "$src/makedefs/MakeInc.def"; exit 1; }
#        Next panic: NULL g_crypto_funcs in kmem_crypto_init (EARLY_BOOT). On macOS the closed
#        corecrypto.kext registers those functions; this kernel boots without kexts. Register our own
#        minimal RNG for the four random_* entries kmem uses (the others stay NULL until something needs them).
cat >> "$src/libkern/crypto/register_crypto.c" <<'EOF'

/*
 * fix-xcode16 (fire bring-up): no corecrypto.kext, so provide the random_* entries kmem needs at
 * EARLY_BOOT. shortcut: xorshift64 seeded from early_random(); kmem's generator is documented as
 * non-cryptographic, but random_generate/uniform are not: replace with a real DRBG before relying on them.
 */
#include <kern/startup.h>
#include <string.h>
extern uint64_t early_random(void);

static void
df_rng_generate(crypto_random_ctx_t ctx, void *random, size_t random_size)
{
	uint64_t *state = ctx;
	uint8_t *out = random;
	while (random_size) {
		uint64_t x = *state;
		x ^= x << 13; x ^= x >> 7; x ^= x << 17;
		*state = x;
		size_t n = random_size < sizeof(x) ? random_size : sizeof(x);
		memcpy(out, &x, n);
		out += n;
		random_size -= n;
	}
}

static void
df_rng_uniform(crypto_random_ctx_t ctx, uint64_t bound, uint64_t *random)
{
	uint64_t x;
	df_rng_generate(ctx, &x, sizeof(x));
	*random = bound ? x % bound : 0;
}

static size_t
df_rng_kmem_ctx_size(void)
{
	return sizeof(uint64_t);
}

static void
df_rng_kmem_init(crypto_random_ctx_t ctx)
{
	*(uint64_t *)ctx = early_random() | 1;   /* xorshift state must be non-zero */
}

/* cc_rand_generate()/random_buf() (skywalk_init, ...) go through ccrng_fn: back it with read_random(),
 * i.e. the kernel PRNG installed in prng_random.c. */
#include <corecrypto/ccrng.h>
#include <corecrypto/ccsha2.h>
extern void read_random(void *buffer, u_int numbytes);

static int
df_ccrng_generate(struct ccrng_state *rng __unused, size_t outlen, void *out)
{
	read_random(out, (u_int)outlen);
	return 0;
}

static struct ccrng_state df_ccrng_state = { .generate = df_ccrng_generate };

static struct ccrng_state *
df_ccrng(int *error)
{
	if (error) {
		*error = 0;
	}
	return &df_ccrng_state;
}

/* MD5 (RFC 1321) as a ccdigest_info, for MD5Init/Update/Final (HFS derives the volume UUID with it;
 * the first HFS+ root mount panicked in MD5Init on the NULL ccmd5_di). Init and update are the
 * built-in ccdigest_init/ccdigest_update, which keep the ctx as [u64 nbits][state][block][u32 num]
 * and count 512 bits per compressed block; MD5 only differs in its little-endian length/output. */
static const uint32_t df_md5_iv[4] = { 0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476 };
static const uint32_t df_md5_k[64] = {
	0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
	0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
	0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
	0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
	0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
	0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
	0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
	0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391,
};
static const uint8_t df_md5_r[64] = {
	7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
	5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
	4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
	6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21,
};
static void
df_md5_compress(ccdigest_state_t state, size_t nblocks, const void *data)
{
	uint32_t *h = (uint32_t *)state;
	const uint8_t *p = data;
	while (nblocks--) {
		uint32_t m[16], a = h[0], b = h[1], c = h[2], d = h[3];
		for (int i = 0; i < 16; i++) {
			m[i] = (uint32_t)p[4 * i] | ((uint32_t)p[4 * i + 1] << 8) | ((uint32_t)p[4 * i + 2] << 16) | ((uint32_t)p[4 * i + 3] << 24);
		}
		for (int i = 0; i < 64; i++) {
			uint32_t f;
			int g;
			if (i < 16) {
				f = (b & c) | (~b & d); g = i;
			} else if (i < 32) {
				f = (d & b) | (~d & c); g = (5 * i + 1) & 15;
			} else if (i < 48) {
				f = b ^ c ^ d; g = (3 * i + 5) & 15;
			} else {
				f = c ^ (b | ~d); g = (7 * i) & 15;
			}
			uint32_t t = d;
			d = c;
			c = b;
			uint32_t x = a + f + df_md5_k[i] + m[g];
			b = b + ((x << df_md5_r[i]) | (x >> (32 - df_md5_r[i])));
			a = t;
		}
		h[0] += a; h[1] += b; h[2] += c; h[3] += d;
		p += 64;
	}
}
static void
df_md5_final(const struct ccdigest_info *di, ccdigest_ctx_t ctx, unsigned char *digest)
{
	uint8_t tmp[8 + 16 + 64 + 8];               /* nbits, state, block, num (clone, as ccdigest_final_64be) */
	__builtin_memcpy(tmp, ctx, sizeof(tmp));
	uint64_t *nbits = (uint64_t *)(void *)tmp;
	uint32_t *st = (uint32_t *)(void *)(tmp + 8);
	uint8_t *blk = tmp + 8 + 16;
	unsigned int *num = (unsigned int *)(void *)(tmp + 8 + 16 + 64);
	if (*num >= 64) {
		*num = 0;
	}
	*nbits += (uint64_t)*num * 8;
	blk[(*num)++] = 0x80;
	if (*num > 56) {
		while (*num < 64) {
			blk[(*num)++] = 0;
		}
		di->compress((ccdigest_state_t)(void *)st, 1, blk);
		*num = 0;
	}
	while (*num < 56) {
		blk[(*num)++] = 0;
	}
	for (int i = 0; i < 8; i++) {
		blk[56 + i] = (uint8_t)(*nbits >> (8 * i));
	}
	di->compress((ccdigest_state_t)(void *)st, 1, blk);
	for (int i = 0; i < 16; i++) {
		digest[i] = (uint8_t)(st[i / 4] >> (8 * (i % 4)));
	}
	__builtin_memset(tmp, 0, sizeof(tmp));
}
static const struct ccdigest_info df_md5_di = {
	.output_size = 16,
	.state_size = 16,
	.block_size = 64,
	.oid_size = 0,
	.oid = NULL,
	.initial_state = df_md5_iv,
	.compress = df_md5_compress,
	.final = df_md5_final,
};

static struct crypto_functions df_crypto_funcs = {
	.ccrng_fn = df_ccrng,
	.random_generate_fn = df_rng_generate,
	.random_uniform_fn = df_rng_uniform,
	.random_kmem_ctx_size_fn = df_rng_kmem_ctx_size,
	.random_kmem_init_fn = df_rng_kmem_init,
};

static void
df_crypto_register(void)
{
	/* SHA256_Init (vm_kernel_addrhash, ...) uses ccsha256_di: the kernel's built-in osfmk/corecrypto one. */
	df_crypto_funcs.ccsha256_di = ccsha256_di();
	df_crypto_funcs.ccdigest_init_fn = ccdigest_init;     /* SHA256_Init/Update go through these two; */
	df_crypto_funcs.ccdigest_update_fn = ccdigest_update; /* SHA256_Final calls di->final directly */
	df_crypto_funcs.ccmd5_di = &df_md5_di;
	register_crypto_functions(&df_crypto_funcs);
}
STARTUP(EARLY_BOOT, STARTUP_RANK_FIRST, df_crypto_register);
EOF
echo "fix-xcode16: registered a minimal kmem RNG in place of corecrypto.kext"

#        Next panic: instruction fetch at 0 from read_random(): the kernel PRNG (cckprng) is also
#        registered by corecrypto.kext via register_and_init_prng(). Install our own on first use.
prng_c="$src/osfmk/prng/prng_random.c"
perl -0pi -e 's|(static SECURITY_READ_ONLY_LATE\(int\) prng_ready;\n)|$1static void df_prng_install(void); /* fix-xcode16 */\n|' "$prng_c"
perl -0pi -e 's|(\nread_random\(void \* buffer, u_int numbytes\)\n\{\n)|$1\tif (!prng_ready) {\n\t\tdf_prng_install(); /* fix-xcode16 */\n\t}\n|; s|(\nwrite_random\(void \* buffer, u_int numbytes\)\n\{\n)|$1\tif (!prng_ready) {\n\t\tdf_prng_install(); /* fix-xcode16 */\n\t}\n|' "$prng_c"
cat >> "$prng_c" <<'EOF'

/*
 * fix-xcode16 (fire bring-up): no corecrypto.kext, so no cckprng. Minimal per-CPU generator
 * registered through the normal register_and_init_prng() path on first use.
 * shortcut: xorshift64* seeded from bootseed + timebase is NOT cryptographically secure;
 * replace with a real DRBG (e.g. HMAC-DRBG over the kernel's SHA256) before trusting /dev/random.
 */
static uint64_t df_prng_state[MAX_CPUS];
static struct cckprng_ctx df_prng_ctx;

static uint64_t
df_prng_mix(const void *p, size_t n, uint64_t h)
{
	const uint8_t *b = p;
	for (size_t i = 0; i < n; i++) {
		h = (h ^ b[i]) * 0x100000001b3ULL;   /* FNV-1a */
	}
	return h;
}

static void
df_prng_init_with_getentropy(struct cckprng_ctx *ctx __unused, unsigned max_ngens __unused, size_t seed_nbytes,
    const void *seed, size_t nonce_nbytes, const void *nonce, cckprng_getentropy getentropy __unused,
    void *getentropy_arg __unused)
{
	uint64_t h = df_prng_mix(seed, seed_nbytes, 0xcbf29ce484222325ULL);
	h = df_prng_mix(nonce, nonce_nbytes, h);
	for (unsigned i = 0; i < MAX_CPUS; i++) {
		df_prng_state[i] = (h ^ (0x9e3779b97f4a7c15ULL * (i + 1))) | 1;
	}
}

static void
df_prng_initgen(struct cckprng_ctx *ctx __unused, unsigned gen_idx __unused)
{
}

static void
df_prng_reseed(struct cckprng_ctx *ctx __unused, size_t nbytes, const void *seed)
{
	for (unsigned i = 0; i < MAX_CPUS; i++) {
		df_prng_state[i] = df_prng_mix(seed, nbytes, df_prng_state[i]) | 1;
	}
}

static void
df_prng_refresh(struct cckprng_ctx *ctx __unused)
{
}

static void
df_prng_generate(struct cckprng_ctx *ctx __unused, unsigned gen_idx, size_t nbytes, void *out)
{
	uint64_t *s = &df_prng_state[gen_idx < MAX_CPUS ? gen_idx : 0];
	uint8_t *o = out;
	while (nbytes) {
		uint64_t x = *s;
		x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
		*s = x;
		x *= 0x2545F4914F6CDD1DULL;   /* xorshift64* */
		size_t n = nbytes < sizeof(x) ? nbytes : sizeof(x);
		memcpy(o, &x, n);
		o += n;
		nbytes -= n;
	}
}

static const struct cckprng_funcs df_prng_funcs = {
	.initgen = df_prng_initgen,
	.reseed = df_prng_reseed,
	.refresh = df_prng_refresh,
	.generate = df_prng_generate,
	.init_with_getentropy = df_prng_init_with_getentropy,
};

static void
df_prng_install(void)
{
	register_and_init_prng(&df_prng_ctx, &df_prng_funcs);
}
EOF
test "$(grep -c 'df_prng_install(); /\* fix-xcode16 \*/' "$prng_c")" -eq 2 || { echo "fix-xcode16: prng install hooks missing"; grep -n df_prng_install "$prng_c"; exit 1; }
echo "fix-xcode16: installed a minimal kernel PRNG in place of cckprng"

#        Next panic: "image4 interface not available" (kern_trustcache.c, kernel_bootstrap_thread).
#        img4if/amfi come from the closed AppleImage4/AMFI kexts. Our userland is open source and
#        unsigned, so run without trust caches: leave the runtime NULL and make every entry point
#        report "not found / not supported" instead of dereferencing it.
tc_c="$src/bsd/kern/kern_trustcache.c"
perl -0pi -e 's|(\tallow_legacy_caches = true;\n#endif\n\n)\t/\* Image4 interface needs to be available \*/\n\tif \(img4if == NULL\) \{\n\t\tpanic\("image4 interface not available"\);\n\t\}\n|$1\t/* fix-xcode16: no AppleImage4/AMFI kexts on fire: run without trust caches */\n\tif (img4if == NULL \|\| amfi == NULL) {\n\t\ttrust_cache_rt = NULL;\n\t\tlck_rw_init(&trust_cache_rt_lock, &trust_cache_lck_grp, 0);\n\t\treturn;\n\t}\n|' "$tc_c"
perl -0pi -e '
  s|(\ncheck_trust_cache_runtime_for_uuid\(\n[^{]*\{\n\tkern_return_t ret = KERN_DENIED;\n)|$1\n\tif (trust_cache_rt == NULL) {\n\t\treturn KERN_NOT_SUPPORTED; /* fix-xcode16 */\n\t}\n|;
  s|(\nload_trust_cache_with_type\(\n[^{]*\{\n)|$1\tif (trust_cache_rt == NULL) {\n\t\treturn KERN_NOT_SUPPORTED; /* fix-xcode16 */\n\t}\n|;
  s|(\nload_legacy_trust_cache\(\n[^{]*\{\n)|$1\tif (trust_cache_rt == NULL) {\n\t\treturn KERN_NOT_SUPPORTED; /* fix-xcode16 */\n\t}\n|;
  s|(\nquery_trust_cache\(\n[^{]*\{\n)|$1\tif (trust_cache_rt == NULL) {\n\t\treturn KERN_NOT_FOUND; /* fix-xcode16 */\n\t}\n|;
' "$tc_c"
grep -q 'run without trust caches' "$tc_c" || { echo "fix-xcode16: trust cache init not patched"; exit 1; }
test "$(grep -c 'trust_cache_rt == NULL) {' "$tc_c")" -eq 5 || { echo "fix-xcode16: expected 4 trust cache NULL guards + load_static"; grep -n 'trust_cache_rt == NULL' "$tc_c"; exit 1; }
echo "fix-xcode16: trust caches disabled (no AppleImage4/AMFI)"

#        Next panic: undefined "mrs x4, SSBS" in Switch_context. The A55 reports ID_AA64PFR1.SSBS = 1
#        (PSTATE bit only); the MRS/MSR SSBS register needs FEAT_SSBS2 (= 2), but commpage.c sets
#        gARM_FEAT_SSBS from >= 1. Require 2, which is what cswitch.s actually uses.
cp_c="$src/osfmk/arm/commpage/commpage.c"
perl -pi -e 's|if \(\(pfr1 & ID_AA64PFR1_EL1_SSBS_MASK\) >= ID_AA64PFR1_EL1_SSBS_EN\) \{|if ((pfr1 & ID_AA64PFR1_EL1_SSBS_MASK) >= (2ull << ID_AA64PFR1_EL1_SSBS_OFFSET)) { /* fix-xcode16: MRS SSBS needs FEAT_SSBS2 */|' "$cp_c"
grep -q 'MRS SSBS needs FEAT_SSBS2' "$cp_c" || { echo "fix-xcode16: SSBS2 check not patched"; exit 1; }

#        IOKit is up. Next panic: "Unable to find driver for this platform: fire" from IOPanicPlatform,
#        the catch-all that matches when no platform kext does (VMAPPLE uses the closed
#        AppleVirtualPlatform). Let the catch-all run the generic IOPlatformExpert instead.
pe_cpp="$src/iokit/Kernel/IOPlatformExpert.cpp"
perl -0pi -e 's|\tpanic\("Unable to find driver for this platform: \\"%s\\".",\n\t    platform_name\);\n\n\treturn false;|\t/* fix-xcode16: no platform kext on fire: fall back to the generic IOPlatformExpert */\n\tIOLog("fire: no driver for platform \\"%s\\", using generic IOPlatformExpert\\n", platform_name);\n\tbool df_ok = IOPlatformExpert::start(provider);\n\t/* fix-xcode16: AppleARMSMP (needs a platform interrupt controller) normally calls ml_set_max_cpus;\n\t * without it kperf_init_early blocks forever in ml_wait_max_cpus. Boot CPU only for now. */\n\t/* fix-xcode16: max cpus now set by df_AppleARMSMP.cpp cpu_boot_thread */\n\t/* fix-xcode16: platform drivers registerService() at the end of start(); without it\n\t * IOSecureBSDRoot\x27s waitForMatchingService("IOPlatformExpert") times out and returns NULL. */\n\tif (df_ok) {\n\t\tregisterService();\n\t\tdf_mfb_attach(this); /* fix-xcode16 P6 */\n\t}\n\treturn df_ok;|' "$pe_cpp"
perl -0pi -e 's|^|extern "C" void ml_set_max_cpus(unsigned int); /* fix-xcode16 */\n|' "$pe_cpp"
perl -0pi -e 's|^|extern "C" void df_mfb_attach(class IOService *); /* fix-xcode16 P6 */\n|' "$pe_cpp"
cp "$(dirname "$0")/df_apple_logo.h" "$src/iokit/Kernel/df_apple_logo.h"
cat "$(dirname "$0")/df_mfb.cpp" >> "$pe_cpp"
cp "$(dirname "$0")/df_wallpaper.bin" "$src/iokit/Kernel/df_wallpaper.bin"
df_wall_abs="$(cd "$src/iokit/Kernel" && pwd)/df_wallpaper.bin"
perl -pi -e "s|\@DF_WALL_PATH\@|$df_wall_abs|g" "$pe_cpp"
grep -q 'df_wallpaper.bin' "$pe_cpp" && ! grep -q '@DF_WALL_PATH@' "$pe_cpp" || { echo "fix-xcode16: wallpaper path not set"; exit 1; }
cat "$(dirname "$0")/df_hid.cpp" >> "$pe_cpp"
grep -q 'df_hid_attach(IOService' "$pe_cpp" || { echo "fix-xcode16: df_hid.cpp not appended"; exit 1; }
#        P6: log matching dictionaries backboardd asks IOKit for
perl -0pi -e 's/(\nIOService::getMatchingServices\(\s*OSDictionary\s*\*\s*matching\s*\)\s*\{\n)/$1\tdf_match_log("get", matching); \/\* fix-xcode16 P6 \*\/\n/; s/(\nIOService::copyMatchingService\(\s*OSDictionary\s*\*\s*matching\s*\)\s*\{\n)/$1\tdf_match_log("copy", matching); \/\* fix-xcode16 P6 \*\/\n/; s/(\nIOService::addMatchingNotification\(\s*const OSSymbol\s*\*\s*type,\s*OSDictionary\s*\*\s*matching,[^{;]*?SInt32\s+priority\s*\)\s*\{\n)/$1\tdf_match_log("notify", matching); \/\* fix-xcode16 P6 \*\/\n/g; s/^/extern "C" void df_match_log(const char *, class OSDictionary *); \/\* fix-xcode16 P6 \*\/\n/' "$src/iokit/Kernel/IOService.cpp"
grep -c 'df_match_log("' "$src/iokit/Kernel/IOService.cpp" | grep -qv '^0$' || { echo "fix-xcode16: df_match_log hooks missing"; grep -n -A2 '^IOService::getMatchingServices\|^IOService::copyMatchingService\|^IOService::addMatchingNotification' "$src/iokit/Kernel/IOService.cpp"; exit 1; }
echo "fix-xcode16: df_match_log hooks: $(grep -c 'df_match_log("' "$src/iokit/Kernel/IOService.cpp")"
grep -q 'df_mfb_attach(this)' "$pe_cpp" || { echo "fix-xcode16: df_mfb not hooked"; exit 1; }
grep -q 'using generic IOPlatformExpert' "$pe_cpp" || { echo "fix-xcode16: IOPanicPlatform not patched"; grep -n -A8 'IOPanicPlatform::start' "$pe_cpp"; exit 1; }
#        Return real Apple hardware target & product name for iOS 16 launchd (iPhone X: d221ap / iPhone10,6)
perl -0pi -e 's@(\nPEGetTargetName\([^{]*\{\n)@$1\tstrlcpy(name, "d221ap", maxLength); return true; /* fix-xcode16 */\n@' "$pe_cpp"
grep -q 'strlcpy(name, "d221ap", maxLength);' "$pe_cpp" || { echo "fix-xcode16: PEGetTargetName patch missing"; exit 1; }
perl -0pi -e 's@(\nPEGetProductName\([^{]*\{\n)@$1\tstrlcpy(name, "iPhone10,6", maxLength); return true; /* fix-xcode16 */\n@' "$pe_cpp"
grep -q 'strlcpy(name, "iPhone10,6", maxLength);' "$pe_cpp" || { echo "fix-xcode16: PEGetProductName patch missing"; exit 1; }

#        First on-screen kernel log on fire ends right after the platform expert: IOKitInitializeTime
#        waits up to 30 s for an IORTC resource (closed RTC kext). No Darwin RTC driver on fire: skip it,
#        as xnu already does for BCM2837.
sio_cpp="$src/iokit/Kernel/IOStartIOKit.cpp"
perl -0pi -e 's|// RTC is not present on this target\n#ifndef BCM2837\n|// RTC is not present on this target\n#if 0 /* fix-xcode16: no Darwin RTC driver on fire */\n|' "$sio_cpp"
grep -q 'no Darwin RTC driver on fire' "$sio_cpp" || { echo "fix-xcode16: IORTC wait not removed"; exit 1; }

#        With the RTC wait gone the log still stops after the platform expert, and the IRQ status line
#        never appears (no IRQ at all). Make the kernel_bootstrap step log always visible on screen,
#        and dump the GIC/timer state at the end of pe_init_fiq.
st_c="$src/osfmk/kern/startup.c"
perl -0pi -e 's|\tif \(\(startup_debug & STARTUP_DEBUG_VERBOSE\) &&\n\t    startup_phase >= STARTUP_SUB_KPRINTF\) \{\n\t\tkprintf\("kernel_bootstrap: %s\\n", message\);\n\t\}|\tprintf("kernel_bootstrap: %s\\n", message); /* fix-xcode16: fire on-screen trace */|; s|\tif \(\(startup_debug & STARTUP_DEBUG_VERBOSE\) &&\n\t    startup_phase >= STARTUP_SUB_KPRINTF\) \{\n\t\tkprintf\("kernel_bootstrap_thread: %s\\n", message\);\n\t\}|\tprintf("kernel_bootstrap_thread: %s\\n", message); /* fix-xcode16: fire on-screen trace */|' "$st_c"
test "$(grep -c 'fire on-screen trace' "$st_c")" -eq 2 || { echo "fix-xcode16: bootstrap trace not patched"; grep -n -A6 '^kernel_bootstrap_log\|^kernel_bootstrap_thread_log' "$st_c"; exit 1; }
fiq_dump_c="$src/pexpert/arm/pe_fiq.c"
perl -0pi -e 's|(\t__builtin_arm_isb\(ISB_SY\);\n\}\n#else\nvoid\npe_init_fiq)|\t{ /* fix-xcode16: GIC/timer state dump (printf is already declared here) */\n\t\tprintf("fire gic: ISENABLER0=%x IGROUPR0=%x IPRIO27=%x WAKER=%x GICD_CTLR=%x\\n",\n\t\t    gicr_read32(GICR_ISENABLER0), gicr_read32(GICR_IGROUPR0), gicr_read32(0x10418) >> 24, gicr_read32(GICR_WAKER), gicd_read32(GICD_CTLR));\n\t\tprintf("fire icc: PMR=%llx IGRPEN1=%llx CTLR=%llx SRE=%llx CNTV_CTL=%llx DAIF=%llx\\n",\n\t\t    __builtin_arm_rsr64("ICC_PMR_EL1"), __builtin_arm_rsr64("ICC_IGRPEN1_EL1"), __builtin_arm_rsr64("ICC_CTLR_EL1"),\n\t\t    __builtin_arm_rsr64("ICC_SRE_EL1"), __builtin_arm_rsr64("CNTV_CTL_EL0"), __builtin_arm_rsr64("DAIF"));\n\t}\n$1|' "$fiq_dump_c"
grep -q 'GIC/timer state dump' "$fiq_dump_c" || { echo "fix-xcode16: GIC dump not inserted"; exit 1; }
#        Timer IRQs now flow, but the log still ends after the platform expert while kernel_bootstrap_thread
#        has moved on to bsd_init (silent: its trace is kprintf behind DEBUG_BSDINIT 0). Show it on screen.
bi_c="$src/bsd/kern/bsd_init.c"
perl -0pi -e 's|#define DEBUG_BSDINIT 0\n|#define DEBUG_BSDINIT 1 /* fix-xcode16: fire on-screen trace */\n|; s|#define bsd_init_kprintf\(x, \.\.\.\) kprintf\("bsd_init: " x, ## __VA_ARGS__\)|#define bsd_init_kprintf(x, ...) printf("bsd_init: " x, ## __VA_ARGS__)|' "$bi_c"
grep -q 'define bsd_init_kprintf(x, ...) printf' "$bi_c" && grep -q 'DEBUG_BSDINIT 1' "$bi_c" || { echo "fix-xcode16: bsd_init trace not enabled"; exit 1; }
#        BSD is up on fire (Regents copyright banner). Next panic: pthread kext not loaded (open-source
#        libpthread, but shipped as a kext; no kexts here). Boot on without it for now.
#        shortcut: userland threads need libpthread's kern part built into the kernel before launchd.
pt_c="$src/bsd/pthread/pthread_shims.c"
perl -0pi -e '
  s|\tif \(!pthread_functions\) \{\n\t\tpanic\("pthread kernel extension not loaded \(function table is NULL\)."\);\n\t\}\n\tpthread_functions->pthread_init\(\);|\tif (!pthread_functions) {\n\t\tprintf("fire: pthread kext not loaded, continuing without it\\n"); /* fix-xcode16 */\n\t\treturn;\n\t}\n\tpthread_functions->pthread_init();|;
  s|(\npth_proc_hashinit\(proc_t p\)\n\{\n)|$1\tif (!pthread_functions) {\n\t\treturn; /* fix-xcode16 */\n\t}\n|;
  s|(\npth_proc_hashdelete\(proc_t p\)\n\{\n)|$1\tif (!pthread_functions) {\n\t\treturn; /* fix-xcode16 */\n\t}\n|;
' "$pt_c"
test "$(grep -c 'fix-xcode16' "$pt_c")" -eq 3 || { echo "fix-xcode16: pthread shims not patched"; grep -n -A6 'pthread_init(void)\|pth_proc_hash' "$pt_c"; exit 1; }
#        Next panic (after dlil/socketinit/domaininit): tcp_tfo_init -> aes_encrypt_key128 -> NULL
#        g_crypto_funcs->ccaes_cbc_encrypt (corecrypto.kext provides AES). Skip TCP Fast Open without AES.
#        shortcut: fill AES/SHA into the crypto table (or port corecrypto) before networking matters.
tcp_c="$src/bsd/netinet/tcp_subr.c"
perl -0pi -e 's|(static void\ntcp_tfo_init\(void\)\n\{\n\tu_char key\[TCP_FASTOPEN_KEYLEN\];\n\n)|#include <libkern/crypto/register_crypto.h> /* fix-xcode16 */\nextern crypto_functions_t g_crypto_funcs;\n$1\tif (g_crypto_funcs == NULL \|\| g_crypto_funcs->ccaes_cbc_encrypt == NULL) {\n\t\tprintf("fire: no AES (corecrypto.kext absent), TCP Fast Open disabled\\n"); /* fix-xcode16 */\n\t\treturn;\n\t}\n|' "$tcp_c"
grep -q 'TCP Fast Open disabled' "$tcp_c" || { echo "fix-xcode16: tcp_tfo_init not guarded"; grep -n -A6 '^tcp_tfo_init' "$tcp_c"; exit 1; }

#        Root device: fire boots with rd=md0 and a /chosen/memory-map "RAMDisk" in the ADT; mockfs mounts it
#        and serves it as /sbin/launchd (PID 1).
#        a) The loader cannot know the final physical address when the ADT is packed, so on fire the
#           RAMDisk base is the kernel VA (virtBase + offset); use it as-is instead of ml_static_ptovirt.
iobsd_cpp="$src/iokit/bsddev/IOKitBSDInit.cpp"
perl -pi -e 's|\(void\)mdevadd\(-1, ml_static_ptovirt\(ramdParms\[0\]\) >> 12,|(void)mdevadd(-1, ramdParms[0] >> 12, /* fix-xcode16: fire passes a kernel VA */|' "$iobsd_cpp"
grep -q 'fire passes a kernel VA' "$iobsd_cpp" || { echo "fix-xcode16: RAMDisk VA patch failed"; grep -n 'mdevadd(-1' "$iobsd_cpp"; exit 1; }
#        b) RELEASE kernels refuse static arm64 executables; our PID 1 is a static Mach-O (no dyld yet).
ml_c="$src/bsd/kern/mach_loader.c"
perl -0pi -e 's#(\t\t\t/\* Check properties of static executables \(disallowed except for development\) \*/\n)\#if !\(DEVELOPMENT \|\| DEBUG\)\n#$1\#if 0 /* fix-xcode16: fire PID 1 is a static Mach-O */\n#' "$ml_c"
grep -B1 'fire PID 1 is a static Mach-O' "$ml_c" | grep -q 'Check properties of static executables' || { echo "fix-xcode16: static exec patch failed"; grep -n -B2 -A3 'static executables\|fire PID 1' "$ml_c"; exit 1; }
#        c) mockfs bit-rot (Apple never builds it): kalloc_type/kfree_type get mockfs_fsnode_t, a POINTER
#           typedef, so the node allocation is 8 bytes; the typed-free check now refuses to compile it.
mf_c="$src/bsd/miscfs/mockfs/mockfs_fsnode.c"
perl -pi -e 's/kalloc_type\(mockfs_fsnode_t, /kalloc_type(struct mockfs_fsnode, /; s/kfree_type\(mockfs_fsnode_t, fsnp\)/kfree_type(struct mockfs_fsnode, fsnp)/' "$mf_c"
test "$(grep -c 'struct mockfs_fsnode, ' "$mf_c")" -eq 2 || { echo "fix-xcode16: mockfs fsnode alloc not fixed"; grep -n 'kalloc_type\|kfree_type' "$mf_c"; exit 1; }
#           The memory-backed shortcut maps the file straight from memdev's base, but mi_base is a uint32_t
#           page number (our base is a 64-bit kernel VA) and mockfs shifts it by PAGE_SHIFT (14) where memdev
#           uses 12: pmap_find_phys gets a bogus VA -> panic. Read through md0's strategy routine instead.
mfv_c="$src/bsd/miscfs/mockfs/mockfs_vfsops.c"
perl -pi -e 's/(mockfs_mount_data->mockfs_memory_backed = )memdev_info\.mi_mdev;/$1FALSE; \/* fix-xcode16: mi_base truncates a 64-bit VA *\//' "$mfv_c"
grep -q 'mi_base truncates' "$mfv_c" || { echo "fix-xcode16: mockfs memory_backed not disabled"; grep -n 'memory_backed' "$mfv_c"; exit 1; }
#        d) After "BSD root: md0" publishHiddenMedia() looks up the IOMedia metaclass, which lives in the
#           IOStorageFamily kext (absent), and calls applyToInstances on NULL. md0 is no IOMedia: skip it.
iosvc_cpp="$src/iokit/Kernel/IOService.cpp"
perl -0pi -e 's|\tif \(wasHiding\) \{\n\t\tiomediaClass->applyToInstances\(publishHiddenMediaApplier, &ctx\);|\tif (wasHiding && iomediaClass) { /* fix-xcode16: no IOStorageFamily kext on fire */\n\t\tiomediaClass->applyToInstances(publishHiddenMediaApplier, &ctx);|' "$iosvc_cpp"
grep -q 'no IOStorageFamily kext on fire' "$iosvc_cpp" || { echo "fix-xcode16: publishHiddenMedia not guarded"; grep -n -A3 'if (wasHiding)' "$iosvc_cpp"; exit 1; }
echo "fix-xcode16: mockfs root from RAMDisk, static PID 1 allowed"

#        P2: HFS+ root. Compile the open-source HFS core and HFSEncodings (hfs-627.100.6, the macOS 13.5
#        release, APSL) into the kernel, since fire loads no kexts, and register HFS from bsd_init right
#        before the root mount (setconf). df_hfs_glue.c replaces the kext's IOKit glue; df_aks_stub.h
#        stands in for the private AppleKeyStore header. Layout keeps core/ + hfs_encodings/ because
#        hfs.h includes "../hfs_encodings/hfs_encodings.h".
hfs_tag=hfs-627.100.6
hfs_tmp="$(mktemp -d)"
git -c advice.detachedHead=false clone -q --depth 1 --branch "$hfs_tag" https://github.com/apple-oss-distributions/hfs.git "$hfs_tmp" \
	|| { echo "fix-xcode16: hfs clone failed"; exit 1; }
hfs_dst="$src/bsd/miscfs/df_hfs"
rm -rf "$hfs_dst"
mkdir -p "$hfs_dst/core" "$hfs_dst/hfs_encodings"
cp "$hfs_tmp"/core/*.c "$hfs_tmp"/core/*.h "$hfs_dst/core/"
cp "$hfs_tmp"/hfs_encodings/hfs_encodings.c "$hfs_tmp"/hfs_encodings/hfs_encodinghint.c "$hfs_tmp"/hfs_encodings/*.h "$hfs_dst/hfs_encodings/"
rm -rf "$hfs_tmp"
cp "$(dirname "$0")/df_hfs_config.h" "$(dirname "$0")/df_aks_stub.h" "$(dirname "$0")/df_hfs_glue.c" "$hfs_dst/core/"
#        diag: hard hang inside hfs_vnop_write (first file write after launchd_cache_loader). Breadcrumbs A..F.
hrw="$hfs_dst/core/hfs_readwrite.c"
perl -0pi -e 's|(\nagain:\n\t/\*\n\t \* Protect against a size change\.)|\n#define DFW(c) do { static int dfw_n; if (dfw_n++ < 300) printf("hfsw %s\\n", c); } while (0)\nagain:\n\tDFW("A truncate lock");\n\t/*\n\t * Protect against a size change.|' "$hrw"
perl -0pi -e 's|(\tcnode_locked = 1;\n\n\tfilebytes = hfs_blk_to_bytes)|\tDFW("B cnode locked");\n$1|' "$hrw"
perl -0pi -e 's|(\n\tif \(hfs_start_transaction\(hfsmp\) != 0\) \{\n\t\tretval = EINVAL;)|\n\tDFW("C start transaction");$1|' "$hrw"
perl -0pi -e 's|(\n\t\tretval = MacToVFSError\(ExtendFileC \(hfsmp, \(FCB\*\)fp, bytesToAdd,)|\n\t\tDFW("D ExtendFileC");$1|' "$hrw"
perl -0pi -e 's|(\n\t\thfs_systemfile_unlock\(hfsmp, lockflags\);\n)(\n\t\tif \(\(actualBytesAdded == 0\))|$1\t\tDFW("E extended");\n$2|' "$hrw"
perl -0pi -e 's|\n\t\tretval = cluster_write\((vp, uio, fp->ff_size, filesize, head_off,[^,]+,)\s*([^)]+)\);|\n\t\tDFW("F cluster_write");\n\t\tretval = cluster_write($1 ($2) & ~IO_SYNC);\n\t\tDFW("G cluster_done");|' "$hrw"
for m in 'A truncate lock' 'B cnode locked' 'C start transaction' 'D ExtendFileC' 'E extended' 'F cluster_write'; do grep -q "$m" "$hrw" || { echo "fix-xcode16: hfs write breadcrumb '$m' missing"; exit 1; }; done
#        Kernel headers include <TargetConditionals.h> on the kext path (osfmk/kern/debug.h) and the xnu
#        tree has none. Not in EXTERNAL_HEADERS: corecrypto/cc_config.h probes __has_include(<TargetConditionals.h>),
#        so a global copy changes how the kernel itself builds (model_dep.c started wanting
#        iBoot_Stage_2_version). Only HFS gets it (df_hfs_config.h includes it); debug.h skips its
#        include when the macros are already there.
cp "$(dirname "$0")/TargetConditionals.h" "$hfs_dst/core/df_targetconditionals.h"
#        Every kernel header that includes it (debug.h, net/kpi_interface.h, ...) skips the include when
#        the macros are already defined, which only our in-kernel kext code does.
for h in $(grep -rl --include='*.h' '^#[[:space:]]*include <TargetConditionals.h>' "$src/osfmk" "$src/bsd" "$src/libkern" "$src/iokit" "$src/pexpert" "$src/security" 2>/dev/null); do
	perl -pi -e 's|^(#\s*include <TargetConditionals.h>)\s*$|#ifndef __TARGETCONDITIONALS__ /* fix-xcode16: in-kernel kext code brings its own */\n$1\n#endif\n|' "$h"
done
grep -q 'in-kernel kext code brings its own' "$src/osfmk/kern/debug.h" || { echo "fix-xcode16: debug.h TargetConditionals guard missing"; exit 1; }
perl -pi -e 's|#include <AppleKeyStore/AppleKeyStoreFSServices.h>|#include "df_aks_stub.h" /* fix-xcode16 */|' "$hfs_dst/core/hfs_iokit.h"
grep -q 'df_aks_stub.h' "$hfs_dst/core/hfs_iokit.h" || { echo "fix-xcode16: AKS header not replaced"; exit 1; }
#        HFS.kext and HFSEncodings.kext each define the hfs_allocated counter; linked into one kernel they
#        collide, so the encodings code uses the core's (both count through the same hfs.h macros).
perl -pi -e 's|^uint64_t hfs_allocated __attribute__\(\(aligned\(8\)\)\);|/* hfs_allocated: defined in core/hfs_vfsutils.c (fix-xcode16) */|' "$hfs_dst/hfs_encodings/hfs_encodings.c"
grep -q 'hfs_allocated: defined in core' "$hfs_dst/hfs_encodings/hfs_encodings.c" || { echo "fix-xcode16: hfs_allocated duplicate not removed"; exit 1; }
for f in "$hfs_dst"/core/*.c; do perl -0pi -e 's|^|#include "df_hfs_config.h" /* fix-xcode16 */\n|' "$f"; done
for f in "$hfs_dst"/hfs_encodings/*.c; do perl -0pi -e 's|^|#include "../core/df_hfs_config.h" /* fix-xcode16 */\n|' "$f"; done
for f in "$hfs_dst"/core/*.c "$hfs_dst"/hfs_encodings/*.c; do
	printf 'bsd/miscfs/df_hfs/%s\tstandard\n' "${f#"$hfs_dst"/}"
done >> "$src/bsd/conf/files"
test "$(grep -c '^bsd/miscfs/df_hfs/' "$src/bsd/conf/files")" -ge 30 || { echo "fix-xcode16: HFS files not added to bsd/conf/files"; exit 1; }
perl -0pi -e 's|(\n(\t+)bsd_init_kprintf\("calling setconf\\n"\);\n)|\n${2}{ extern void df_hfs_start(void); df_hfs_start(); } /* fix-xcode16: HFS+ before the root mount */$1|' "$src/bsd/kern/bsd_init.c"
grep -q 'df_hfs_start(); } /\* fix-xcode16' "$src/bsd/kern/bsd_init.c" || { echo "fix-xcode16: df_hfs_start hook missing"; exit 1; }
echo "fix-xcode16: HFS+ ($hfs_tag) compiled into the kernel"

#        P3: libpthread's kernel part (bsdthread_*, psynch, thread_selfid; libpthread-514.100.2, the macOS 13.5
#        release, APSL) compiled into the kernel instead of pthread.kext, registered from bsd_init right before
#        pthread_init (the shim panicked/skipped without it). Kext view as for HFS (df_pth_config.h). The
#        user-side headers it needs (pthread/qos*.h, sys/qos*.h, sys/_pthread/*) come from the same release,
#        include/ then private/ (as Xcode searches), and includes of them are rewritten to relative paths so
#        they never mix with the kernel's own headers.
pth_tag=libpthread-514.100.2
pth_tmp="$(mktemp -d)"
git -c advice.detachedHead=false clone -q --depth 1 --branch "$pth_tag" https://github.com/apple-oss-distributions/libpthread.git "$pth_tmp" \
	|| { echo "fix-xcode16: libpthread clone failed"; exit 1; }
pth_dst="$src/bsd/pthread/df_libpthread"
rm -rf "$pth_dst"
mkdir -p "$pth_dst/kern" "$pth_dst/hdr" "$pth_dst/hdrp"
cp "$pth_tmp"/kern/*.c "$pth_tmp"/kern/*.h "$pth_dst/kern/"
cp -R "$pth_tmp"/include/. "$pth_dst/hdr/"       # public headers
cp -R "$pth_tmp"/private/. "$pth_dst/hdrp/"      # private ones; private pthread/qos.h #include_next's the public one
find "$pth_dst/hdr" "$pth_dst/hdrp" -type f ! -name '*.h' -delete
rm -rf "$pth_tmp"
cp "$(dirname "$0")/df_pth_config.h" "$pth_dst/kern/"
cp "$(dirname "$0")/TargetConditionals.h" "$pth_dst/kern/df_targetconditionals.h"
(
	cd "$pth_dst"
	# kern sources: "kern/X" -> "X", "pthread/X" -> private copy if any else public, TargetConditionals -> ours
	for f in kern/*.c kern/*.h; do
		perl -pi -e 's|#include "kern/|#include "|; s{#include "(pthread/[^"]+)"}{ -f "hdrp/$1" ? "#include \"../hdrp/$1\"" : "#include \"../hdr/$1\"" }e; s|#include <TargetConditionals.h>|#include "df_targetconditionals.h"|' "$f"
	done
	# angle includes and include_next of headers we ship -> relative paths: public copy first (that is what
	# the private qos.h's #include_next means), else the private one
	for f in kern/*.c kern/*.h $(find hdr hdrp -name '*.h'); do
		up="$(dirname "$f" | sed -e 's|[^/][^/]*|..|g')"
		perl -pi -e 'BEGIN { $up = shift @ARGV } s{#(\s*)include(?:_next)? <((?:pthread|sys)/[^>]+)>}{ -f "hdr/$2" ? "#$1include \"$up/hdr/$2\"" : -f "hdrp/$2" ? "#$1include \"$up/hdrp/$2\"" : $& }ge' "$up" "$f"
	done
	# kern_trace.h: the kext-view prototype takes vm_offset_t
	perl -pi -e 's|vm_kernel_unslide_or_perm_external\(ptr, &unslid_ptr\)|vm_kernel_unslide_or_perm_external((vm_offset_t)ptr, \&unslid_ptr) /* fix-xcode16 */|' kern/kern_trace.h
	# pthread.kext defines current_uthread(); the kernel has its own
	perl -pi -e 's/\bcurrent_uthread\b/df_pth_current_uthread/g' kern/*.c kern/*.h
	# ... and the kext's pthread_kern callbacks pointer clashes with a kernel global of the same name;
	# the kernel fills it through the pointer passed to pthread_kext_register, so a rename is safe
	perl -pi -e 's/\bpthread_kern\b/df_pthread_kern/g' kern/*.c kern/*.h
	for f in kern/*.c; do perl -0pi -e 's|^|#include "df_pth_config.h" /* fix-xcode16 */\n|' "$f"; done
	# bsd/ objects share one flat directory: libpthread's kern_synch.o replaced the kernel's own
	# (bsd/kern/kern_synch.c: msleep, wakeup, ... went undefined). Prefix the file names.
	for f in kern/*.c; do mv "$f" "kern/df_pth_$(basename "$f")"; done
)
for f in "$pth_dst"/kern/*.c; do
	printf 'bsd/pthread/df_libpthread/kern/%s\tstandard\n' "$(basename "$f")"
done >> "$src/bsd/conf/files"
test "$(grep -c '^bsd/pthread/df_libpthread/' "$src/bsd/conf/files")" -eq 3 || { echo "fix-xcode16: libpthread files not added"; exit 1; }
perl -0pi -e 's|(\n(\t+)pthread_init\(\);\n)|\n${2}{ extern int pthread_start(void *, void *); pthread_start(0, 0); } /* fix-xcode16: built-in pthread.kext */$1|' "$src/bsd/kern/bsd_init.c"
grep -q 'built-in pthread.kext' "$src/bsd/kern/bsd_init.c" || { echo "fix-xcode16: pthread_start hook missing"; exit 1; }
echo "fix-xcode16: libpthread kern ($pth_tag) compiled into the kernel"
avi_c="$(dirname "$arm_init")/../arm64/arm_vm_init.c"
perl -pi -e 's|^(\tva_l1_end = va_l1 \+ \(\(2 \+ \(mem_segments \* 10\))\) << 20\);|$1 + 64) << 20); /* fix-xcode16: room for early io_map */|' "$avi_c"
grep -q 'room for early io_map' "$avi_c" || { echo "fix-xcode16: L3 prealloc patch failed"; exit 1; }
#        With /arm-io/gic in the ADT, fire hangs silently (no panic) in pe_init_fiq. Marks 14-18 bisect it:
#        14 after GICD/GICR io_map, 15 after GICR_WAKER wake, 16 after ICC_SRE, 17 after BPR0/PMR/CTLR,
#        18 at the end (after GICD_CTLR + ICC_IGRPEN0).
fiq_c="$src/pexpert/arm/pe_fiq.c"
perl -0pi -e 's|^|extern void df_mark(int); /* fix-xcode16: fire bring-up */\n|' "$fiq_c"
perl -pi -e '
  if (!$a && /^\t\tgicr_size = gicr_size_prop;/) { $_ .= "\t\tdf_mark(14);\n"; $a = 1; }
  elsif (!$b && m{^\t// Configure timers and legacy FIQ to be group 0}) { $_ = "\tdf_mark(15);\n$_"; $b = 1; }
  elsif (!$c && m{^\t// Set priority masks and binary point for group 0}) { $_ = "\tdf_mark(16);\n$_"; $c = 1; }
  elsif (!$d && m{^\t// Enable the forwarding of the vtimer interrupt}) { $_ = "\tdf_mark(17);\n$_"; $d = 1; }
  elsif (!$e && /^\t__builtin_arm_wsr64\("ICC_IGRPEN0_EL1", 1\);/) { $_ .= "\tdf_mark(18);\n"; $e = 1; }
' "$fiq_c"
test "$(grep -c 'df_mark(1[4-8]);' "$fiq_c")" -eq 5 || { echo "fix-xcode16: expected df_mark 14-18 in pe_fiq.c"; grep -n df_mark "$fiq_c"; exit 1; }
#        Fire reached mark 16-17 and hung: the Group 0 (FIQ) setup. On MediaTek the secure firmware owns
#        Group 0; a Non-secure EL1 kernel (Linux on this phone) only uses Group 1. Use Group 1 instead:
#        no IGROUPR0 write (NS can't regroup), BPR1/IGRPEN1 instead of BPR0/IGRPEN0, leave GICD_CTLR alone.
perl -0pi -e '
  s|\tgicr_write32\(GICR_IGROUPR0, 0x81FFFFFF\);\n|\t/* fix-xcode16: NS EL1 cannot regroup; PPIs stay Group 1 NS */\n|;
  s|"ICC_BPR0_EL1"|"ICC_BPR1_EL1"|;
  s#\tuint32_t gicd_ctlr = gicd_read32\(GICD_CTLR\);\n\tgicd_ctlr \|= GICD_CTLR_ENABLEGRP0;\n\tgicd_write32\(GICD_CTLR, gicd_ctlr\);\n#\t/* fix-xcode16: GICD_CTLR is configured by the secure firmware */\n#;
  s|"ICC_IGRPEN0_EL1"|"ICC_IGRPEN1_EL1"|;
' "$fiq_c"
for want in 'NS EL1 cannot regroup' 'ICC_BPR1_EL1' 'configured by the secure firmware' 'ICC_IGRPEN1_EL1'; do
	grep -q "$want" "$fiq_c" || { echo "fix-xcode16: pe_fiq Group 1 patch missing: $want"; exit 1; }
done
! grep -q 'GICD_CTLR_ENABLEGRP0\|ICC_IGRPEN0_EL1\|0x81FFFFFF' "$fiq_c" || { echo "fix-xcode16: pe_fiq still has Group 0 setup"; grep -n 'GRP0\|IGRPEN0\|0x81FF' "$fiq_c"; exit 1; }
#        Next panic: kalloc_type_create_zone_for_size wrote entry 126 of its 32-entry stack array; the zone
#        count (x25) was 0xfe10, a uint16 underflow from kalloc_type_apply_policy. Panic with the whole
#        per-sizeclass table (size:unique_sig/total_types/zones_sig/zones_type) to see where it goes wrong.
kalloc_c="$src/osfmk/kern/kalloc.c"
#        The table showed size 32 gets 7+25 = 32 zones: fits the array, so the policy is fine. Only flag a
#        real overflow (> 32), and trap inside the creation loop itself: if i passes 32 while kt_zones
#        says 32, a callee is clobbering the loop's callee-saved registers.
perl -0pi -e 's|(\tfor \(uint16_t i = 0; i < kt_zones; i\+\+\) \{\n\t\tz_name = zalloc_permanent)|\tfor (uint16_t i = 0; i < kt_zones; i++) {\n\t\tif (i >= 32) { panic("fire kt loop overflow: i=%u kt_zones=%u z_size=%lu", i, kt_zones, (unsigned long)z_size); } /* fix-xcode16 */\n\t\tz_name = zalloc_permanent|' "$kalloc_c"
grep -q 'fire kt loop overflow' "$kalloc_c" || { echo "fix-xcode16: kalloc_type loop check not inserted"; exit 1; }
#        Root cause found: the garbage 65535/65024/1939/33472 in kt_zones_type is a zone pointer
#        (0xfffffe00079382c0). Size 32 got 7+25 = 32 zones, but the shared zone needs one more slot
#        (assert n+1 <= 32, compiled out in RELEASE): kt_zones_for_size[32] overflowed into the tables.
#        Clamp every size class to 31 zones, taking the excess from the type zones first.
perl -0pi -e 's|(\t    kt_zones_sig, kt_zones_type, kt_fixed_zones\);\n)|$1\tfor (uint16_t j = 0; j < MAX_K_ZONE(kt_zone_cfg); j++) { /* fix-xcode16: leave room for the shared zone */\n\t\twhile (kt_zones_sig[j] + kt_zones_type[j] + 1 > 32) {\n\t\t\tif (kt_zones_type[j]) { kt_zones_type[j]--; } else { kt_zones_sig[j]--; }\n\t\t}\n\t}\n|' "$kalloc_c"
grep -q 'leave room for the shared zone' "$kalloc_c" || { echo "fix-xcode16: kalloc_type clamp not inserted"; exit 1; }
perl -0pi -e 's|(\t\tassert\(n_zones_sig \+ n_zones_type \+ 1 <= 32\);\n)|\t\tif (n_zones_sig + n_zones_type > 32) { /* fix-xcode16: fire diagnostics */\n\t\t\tstatic char df_kt[1536]; int df_o = 0;\n\t\t\tfor (uint16_t j = 0; j < MAX_K_ZONE(kt_zone_cfg) && df_o < (int)sizeof(df_kt) - 40; j++) {\n\t\t\t\tdf_o += snprintf(df_kt + df_o, sizeof(df_kt) - df_o, "%u:%u/%u/%u/%u ", kt_zone_cfg[j], kt_freq_list[j], kt_freq_list_total[j], kt_zones_sig[j], kt_zones_type[j]);\n\t\t\t}\n\t\t\tpanic("fire kt i=%u budget=%u: %s", i, kt_fixed_zones, df_kt);\n\t\t}\n$1|' "$kalloc_c"
grep -q 'fire kt i=' "$kalloc_c" || { echo "fix-xcode16: kalloc_type diagnostic not inserted"; exit 1; }
#        Next panic: an IRQ during early boot reached PE_handle_ext_interrupt -> gCPUIC (IOKit's interrupt
#        controller, not created yet) == NULL. On VMAPPLE the timer is a Group 0 FIQ; on MediaTek a
#        Non-secure kernel gets it as a Group 1 IRQ (LK already left Group 1 enabled). Ack the GIC in
#        sleh_irq: timer PPIs (27 virtual, 30 physical) go to rtclock_intr exactly as sleh_fiq does.
sleh_c="$src/osfmk/arm64/sleh.c"
cat "$(dirname "$0")/df_thdump.c" >> "$sleh_c"   # fix-xcode16 P6: backboardd thread dump
perl -0pi -e 's|(#if USE_APPLEARMSMP\n)\tPE_handle_ext_interrupt\(\);\n#else|$1\t{ /* fix-xcode16: fire GICv3 Group 1 IRQs */\n\t\textern void df_irq_stat(uint32_t);\n\t\tuint64_t df_iar = __builtin_arm_rsr64("ICC_IAR1_EL1");\n\t\tuint32_t df_id = (uint32_t)(df_iar & 0xffffff);\n\t\t{ extern uint64_t df_irq_pc, df_irq_lr, df_irq_fp, df_irq_ps; df_irq_pc = get_saved_state_pc(state); df_irq_lr = get_saved_state_lr(state); df_irq_fp = get_saved_state_fp(state); df_irq_ps = get_saved_state_cpsr(state); if ((df_irq_ps \& 0x1f) == 0) { extern void df_bb_sample(uint64_t, uint64_t); df_bb_sample(df_irq_pc, df_irq_lr); } }\n\t\tdf_irq_stat(df_id);\n\t\tif (df_id == 27 \|\| df_id == 30) {\n\t\t\tcdp->cpu_decrementer = -1; /* Large */\n\t\t\trtclock_intr(TRUE);\n\t\t}\n\t\t/* shortcut: device IRQs are acked and dropped until an IOKit GIC driver exists */\n\t\tif (df_id < 1020) {\n\t\t\t__builtin_arm_wsr64("ICC_EOIR1_EL1", df_iar);\n\t\t\t/* fire: ICC_CTLR_EL1.EOImode stays 1 (firmware-owned); EOIR then only drops priority, so deactivate explicitly */\n\t\t\tif (__builtin_arm_rsr64("ICC_CTLR_EL1") & 0x2) {\n\t\t\t\t__builtin_arm_wsr64("ICC_DIR_EL1", df_iar);\n\t\t\t}\n\t\t\t__builtin_arm_isb(ISB_SY);\n\t\t}\n\t\tdf_irq_stat(0xffffffffu);\n\t}\n#else|' "$sleh_c"
grep -q 'fire GICv3 Group 1 IRQs' "$sleh_c" || { echo "fix-xcode16: sleh_irq GIC path not inserted"; grep -n -A3 'USE_APPLEARMSMP' "$sleh_c"; exit 1; }
#        SMP: SGI 1 = cross-CPU IPI (df_AppleARMSMP.cpp) -> cpu_signal_handler on the receiving core.
#        Mali-G52 JOB IRQ: SPI 276 (INTID 308) -> df_mali_job_irq().
perl -0pi -e 's|(\t\t/\* shortcut: device IRQs are acked and dropped)|\t\tif (df_id == 1) { extern void df_smp_ipi(void); df_smp_ipi(); } /* fix-xcode16 df_smp */\n\t\tif (df_id == 308) { extern void df_mali_job_irq(void); df_mali_job_irq(); } /* fix-xcode16 df_mali_irq */\n$1|' "$sleh_c"
grep -q 'df_smp \*/' "$sleh_c" || { echo "fix-xcode16: SGI IPI dispatch not inserted"; exit 1; }
grep -q 'df_mali_irq \*/' "$sleh_c" || { echo "fix-xcode16: Mali JOB IRQ dispatch not inserted"; exit 1; }
cp "$(dirname "$0")/df_AppleARMSMP.cpp" "$src/iokit/Kernel/arm/AppleARMSMP.cpp"
#        MT6768 cores are MPIDR aff1 = core, aff0 = 0. Without HAS_CLUSTER the reset vector matches
#        CpuDataEntries on aff0 only, so cpu1 picked cpu0's entry and re-ran start_first_cpu. Use aff1|aff0.
st_s="$src/osfmk/arm64/start.s"
perl -pi -e 's/(\tand\t\tx(?:0|15), x15, )#0xFF(\t+\/\/ CPU number is in MPIDR Affinity Level 0)/$1#0xFFFF$2 \/* fix-xcode16 df_smp aff1 *\//' "$st_s"
[ "$(grep -c 'df_smp aff1' "$st_s")" = 2 ] || { echo "fix-xcode16: start.s MPIDR mask patch failed"; grep -n 'Affinity Level 0' "$st_s"; exit 1; }
ai_c="$src/osfmk/arm/arm_init.c"
perl -0pi -e 's|(\narm_init_cpu\(\n\tcpu_data_t      \*cpu_data_ptr\)\n\{\n)|$1\t{ extern volatile unsigned int df_sec_stage; df_sec_stage = 1; } /* df_smp stage */\n|' "$ai_c"
perl -0pi -e 's|(\tcpu_machine_idle_init\(FALSE\);\n\n\tcpu_init\(\);\n)|$1\t{ extern volatile unsigned int df_sec_stage; df_sec_stage = 2; } /* df_smp stage */\n|' "$ai_c"
[ "$(grep -c 'df_smp stage' "$ai_c")" = 2 ] || { echo "fix-xcode16: arm_init_cpu stage marks missing"; grep -n 'df_smp stage' "$ai_c"; exit 1; }
cat >> "$src/pexpert/arm/pe_fiq.c" <<'DFEOF'

#if HAS_GIC_V3
/* fix-xcode16 df_smp: enable SGIs 0-15 in this core's redistributor (IPIs). */
void df_gicr_enable_sgi(void);
void
df_gicr_enable_sgi(void)
{
	if (!gicd_base) {
		return;
	}
	vm_offset_t gicr_pe_base = find_gicr_pe_base();
	gicr_write32(GICR_ISENABLER0, 0x0000ffff);
}
void df_gicd_enable_spi(uint32_t intid);
void
df_gicd_enable_spi(uint32_t intid)
{
	if (!gicd_base || intid < 32 || intid >= 1020) {
		return;
	}
	uint32_t prio_off = 0x0400u + (intid & ~3u);
	uint32_t sh = (intid & 3u) * 8u;
	uint32_t pv = gicd_read32(prio_off);
	pv = (pv & ~(0xffu << sh)) | (0xa0u << sh);
	gicd_write32(prio_off, pv);
	*(volatile uint64_t *)(gicd_base + 0x6000u + (vm_offset_t)intid * 8u) = 0ULL;
	gicd_write32(0x0100u + (intid / 32u) * 4u, 1u << (intid % 32u));
	__asm__ volatile ("dsb sy" ::: "memory");
}
void df_gicd_disable_spi(uint32_t intid);
void
df_gicd_disable_spi(uint32_t intid)
{
	if (!gicd_base || intid < 32 || intid >= 1020) {
		return;
	}
	gicd_write32(0x0180u + (intid / 32u) * 4u, 1u << (intid % 32u));
	__asm__ volatile ("dsb sy" ::: "memory");
}
#else
void df_gicr_enable_sgi(void);
void
df_gicr_enable_sgi(void)
{
}
void df_gicd_enable_spi(uint32_t intid);
void df_gicd_enable_spi(uint32_t intid) { (void)intid; }
void df_gicd_disable_spi(uint32_t intid);
void df_gicd_disable_spi(uint32_t intid) { (void)intid; }
#endif
DFEOF
#        Log EL0 exceptions (SVC = syscalls of PID 1, aborts = its faults)
perl -0pi -e 's|(\nsleh_synchronous\(arm_context_t \*context, uint32_t esr, vm_offset_t far\)\n\{\n[^\n]*\n\tarm_saved_state_t\s+\* state\s+= &context->ss;\n)|$1\t{ if (!PSR64_IS_USER(get_saved_state_cpsr(state)) && class != 0x24 && class != 0x25) { extern void df_fault_dump(const char *, uint32_t, uint64_t, uint64_t, uint64_t); df_fault_dump("EL1 FAULT", esr, (uint64_t)far, get_saved_state_pc(state), get_saved_state_lr(state)); } } { static int df_n; if (PSR64_IS_USER(get_saved_state_cpsr(state)) && class != 0x15 && ((class != 0x20 && class != 0x24) \|\| (far >> 48) != 0 \|\| far < 0x10000)) { df_n++; /* screen filter: real faults only, not SVC or demand paging */ printf("SEGV el0#%d ec=0x%x esr=0x%x far=0x%llx pc=0x%llx x16=%llu\\n", df_n, (unsigned)class, esr, (unsigned long long)far, (unsigned long long)get_saved_state_pc(state), (unsigned long long)saved_state64(state)->x[16]); if (class != 0x15) { extern int proc_selfpid(void); uint32_t df_sl = 0; vm_shared_region_t df_sr = vm_shared_region_get(current_task()); if (df_sr) { df_sl = df_sr->sr_slide; vm_shared_region_deallocate(df_sr); } printf("SEGV regs pid %d slide 0x%x x19=0x%llx sp=0x%llx lr=0x%llx x0=0x%llx\\n", proc_selfpid(), df_sl, (unsigned long long)saved_state64(state)->x[19], (unsigned long long)saved_state64(state)->sp, (unsigned long long)saved_state64(state)->lr, (unsigned long long)saved_state64(state)->x[0]); if (class == 0x3c) { for (int df_r = 0; df_r < 4; df_r++) { char df_s[160]; size_t df_n = 0; int df_e = copyinstr((user_addr_t)saved_state64(state)->x[df_r], df_s, sizeof(df_s), \&df_n); if (df_e == 0 \|\| df_n > 8) { df_s[sizeof(df_s) - 1] = 0; printf("BRK x%d: %s\\n", df_r, df_s); } } } } if (class != 0x15 && (far >> 48) != 0) { extern uint64_t df_dyld_base; df_dyld_base = (saved_state64(state)->x[19] & ~0x3fffull) - 0x8c000; } } } /* fix-xcode16 */\n|' "$sleh_c"
perl -0pi -e 's|(\nsleh_serror\(arm_context_t \*context, uint32_t esr, vm_offset_t far\)\n\{\n)|$1\t{ extern void df_fault_dump(const char *, uint32_t, uint64_t, uint64_t, uint64_t); df_fault_dump("SERROR", esr, (uint64_t)far, get_saved_state_pc(&context->ss), get_saved_state_lr(&context->ss)); } /* fix-xcode16 */\n|' "$sleh_c"
perl -0pi -e 's|(#include <vm/vm_kern.h>\n)|$1#include <vm/vm_shared_region.h> /* fix-xcode16: slide for the SEGV report */\n|' "$sleh_c"
#        sleh.c handle_user_abort: report only user faults the VM could NOT resolve (COW faults are normal).
perl -0pi -e 's{(\n\t\tcodes\[0\] = result;\n\t\} else if \(is_alignment_fault\(fault_code\)\) \{)}{\n\t\tif (result != KERN_SUCCESS) { extern int proc_selfpid(void); printf("UFAULT pid %d kr %d far 0x%llx pc 0x%llx lr 0x%llx x22 0x%llx x24 0x%llx\\n", proc_selfpid(), result, (unsigned long long)fault_addr, (unsigned long long)get_saved_state_pc(state), (unsigned long long)get_saved_state_lr(state), (unsigned long long)saved_state64(state)->x[22], (unsigned long long)saved_state64(state)->x[24]); } /* fix-xcode16 */$1}' "$sleh_c"
grep -q 'printf("UFAULT pid' "$sleh_c" || { echo "fix-xcode16: UFAULT report missing"; exit 1; }
grep -q 'SEGV el0#' "$sleh_c" || { echo "fix-xcode16: EL0 exception log not inserted"; grep -n -A4 '^sleh_synchronous' "$sleh_c"; exit 1; }
#        Bring-up traces of the launchd exec / first-syscall hangs (EL0 trap, exec steps, process_signature,
#        SVC path, open path, mockfs vnops) are gone: the fixes they led to are the AMFI guards below and the
#        console_write early return. Kept: the execve result line.
exec_c="$src/bsd/kern/kern_exec.c"
#        Start the USB console thread right before PID 1 (threads, IOSleep and the console tty exist).
#        At the top of load_init_program: "attempting to load /sbin/launchd" is printed from three
#        branches, and the first attempt hooked one that does not run.
perl -0pi -e 's|(\nload_init_program\(proc_t p\)\n\{\n)|$1\t{ extern void df_usb_start(void); df_usb_start(); } /* fix-xcode16 */\n|' "$exec_c"
grep -q 'df_usb_start(); } /\* fix-xcode16' "$exec_c" || { echo "fix-xcode16: df_usb_start hook missing"; exit 1; }
perl -0pi -e 's|(df_usb_start\(\); \} /\* fix-xcode16 \*/\n)|$1\t{ extern void df_emmc_probe(void); df_emmc_probe(); } /* fix-xcode16 P5 */\n\t{ extern void df_emmc_devinit(void); df_emmc_devinit(); }\n\t{ extern void df_power_start(void); df_power_start(); } /* fix-xcode16 P9 */\n\t{ extern void df_touch_start(void); df_touch_start(); } /* fix-xcode16 P8 */\n|' "$exec_c"
grep -q 'df_emmc_probe(); } /\* fix-xcode16 P5' "$exec_c" || { echo "fix-xcode16: df_emmc_probe hook missing"; exit 1; }
perl -0pi -e 's|(\t\t\terror = load_init_program_at_path\(p, \(user_addr_t\)scratch_addr, "/sbin/launchd"\);\n)|$1\t\t\tprintf("fire [P7-FSCTL]: /sbin/launchd execve -> %d\\n", error); /* fix-xcode16 */\n|' "$exec_c"
grep -q 'fire \[P7-FSCTL\]:' "$exec_c" || { echo "fix-xcode16: execve result log not inserted"; exit 1; }
perl -0pi -e 's|(\t+error = load_init_program_at_path\(p, \(user_addr_t\)scratch_addr, init_programs\[i\]\);\n)|$1\t\t\tprintf("fire: %s execve -> %d\\n", init_programs[i], error); /* fix-xcode16 */\n|' "$exec_c"
grep -q 'fire: %s execve' "$exec_c" || { echo "fix-xcode16: loop execve result log not inserted"; exit 1; }
perl -pi -e 'if (/^\t\terror = \(\*execsw\[i\]\.ex_imgact\)\(imgp\);/) { $_ = "\t\tprintf(\"fire spawn: %s (pid %d)\\n\", imgp->ip_strings ? imgp->ip_strings : \"?\", p->p_pid);\n$_"; }' "$exec_c"
grep -q 'fire spawn:' "$exec_c" || { echo "fix-xcode16: spawn log not inserted"; exit 1; }
#        Bypass taskgated code signature upcall and launch constraints in process_signature
perl -0pi -e 's@(\nprocess_signature\(proc_t p, struct image_params \*imgp\)\n\{\n)@$1\t/* fix-xcode16: bypass taskgated & launch constraints */\n\timgp->ip_csflags |= CS_VALID | CS_SIGNED | CS_PLATFORM_BINARY;\n\tproc_lock(p);\n\tproc_csflags_update(p, imgp->ip_csflags);\n\tproc_unlock(p);\n\tprintf("fire: process_signature \\"%s\\" (pid %d) OK\\n", p->p_name, p->p_pid);\n\treturn 0;\n@' "$exec_c"
grep -q 'fire: process_signature' "$exec_c" || { echo "fix-xcode16: process_signature bypass missing"; exit 1; }
#        Trace load_machfile and badtoolate in exec_mach_imgact
perl -0pi -e 's@(\tlret = load_machfile\(imgp, mach_header, thread, &map, &load_result\);\n)@\tprintf("fire: load_machfile >\\n");\n$1\tprintf("fire: load_machfile < lret %d\\n", (int)lret);\n@' "$exec_c"
grep -q 'fire: load_machfile' "$exec_c" || { echo "fix-xcode16: load_machfile log missing"; exit 1; }
perl -0pi -e 's@(\nbadtoolate:\n)@$1\tprintf("fire: badtoolate! lret=%d err=%d\\n", (int)lret, error);\n@' "$exec_c"
grep -q 'fire: badtoolate!' "$exec_c" || { echo "fix-xcode16: badtoolate log missing"; exit 1; }
#        mach_loader.c: bypass code signing failures and log dylinker loading
loader_c="$src/bsd/kern/mach_loader.c"
perl -0pi -e 's@(\tfor \(pass = 0; pass <= 3; pass\+\+\) \{\n)@$1\t\tprintf("fire: pmf pass %d\\n", pass);\n@' "$loader_c"
grep -q 'fire: pmf pass %d' "$loader_c" || { echo "fix-xcode16: parse_machfile pass trace missing"; exit 1; }
perl -0pi -e 's@(\t\tif \(!got_code_signatures && cs_process_global_enforcement\(\)\) \{\n\t\t\t)ret = LOAD_FAILURE;@${1}ret = LOAD_SUCCESS; /* fix-xcode16 */@' "$loader_c"
grep -q 'ret = LOAD_SUCCESS; /\* fix-xcode16 \*/' "$loader_c" || { echo "fix-xcode16: mach_loader got_code_signatures patch missing"; exit 1; }
perl -0pi -e 's@(\tret = get_macho_vnode\(name, cputype, header,\n\s+&file_offset, &macho_size, macho_data, &vp, imgp\);\n)@\tprintf("fire: load_dylinker \\"%s\\" (cpu 0x%x)\\n", name, (unsigned)cputype);\n$1\tprintf("fire: get_macho_vnode \\"%s\\" -> ret %d\\n", name, (int)ret);\n@' "$loader_c"
grep -q 'fire: load_dylinker' "$loader_c" || { echo "fix-xcode16: load_dylinker log missing"; exit 1; }
#        ubc_subr.c: always validate code signing pages/ranges without AMFI
ubc_c="$src/bsd/kern/ubc_subr.c"
perl -0pi -e 's@(\ncs_validate_range\([^{]*\{\n)@$1\t(void)vp; (void)pager; (void)page_offset; (void)data; (void)dsize;\n\t*tainted = 0;\n\treturn TRUE; /* fix-xcode16 */\n@' "$ubc_c"
grep -q 'return TRUE; /\* fix-xcode16 \*/' "$ubc_c" || { echo "fix-xcode16: cs_validate_range patch missing"; exit 1; }
perl -0pi -e 's@(\ncs_validate_page\([^{]*\{\n)@$1\t(void)vp; (void)pager; (void)page_offset; (void)data;\n\t*validated_p = VMP_CS_ALL_TRUE; /* fix-xcode16 */\n\t*tainted_p = VMP_CS_ALL_FALSE;\n\t*nx_p = VMP_CS_ALL_FALSE;\n\treturn;\n@' "$ubc_c"
grep -q 'VMP_CS_ALL_TRUE; /\* fix-xcode16 \*/' "$ubc_c" || { echo "fix-xcode16: cs_validate_page patch missing"; exit 1; }
#        ubc_subr.c: guard amfi NULL pointer dereference in accelerate_entitlement_queries and cs_blob_cleanup
perl -0pi -e 's@(\naccelerate_entitlement_queries\([^{]*\{\n)@$1\tif (amfi == NULL) { return 0; } /* fix-xcode16: no AMFI */\n@' "$ubc_c"
grep -q 'if (amfi == NULL) { return 0; }' "$ubc_c" || { echo "fix-xcode16: amfi guard in accelerate_entitlement_queries missing"; exit 1; }
perl -pi -e 's@amfi->OSEntitlements_invalidate\(blob->csb_entitlements\);@if (amfi != NULL) { amfi->OSEntitlements_invalidate(blob->csb_entitlements); } /* fix-xcode16 */@' "$ubc_c"
grep -q 'if (amfi != NULL) { amfi->OSEntitlements_invalidate' "$ubc_c" || { echo "fix-xcode16: amfi OSEntitlements_invalidate guard missing"; exit 1; }
perl -pi -e 's@ret = amfi->OSEntitlements\.@ret = (amfi == NULL) ? KERN_SUCCESS : amfi->OSEntitlements.@' "$ubc_c"
#        ubc_subr.c: return embedded entitlements without AMFI verification
perl -0pi -e 's@(\ncsblob_get_entitlements\([^{]*\{\n)@${1}\tif (csblob && csblob->csb_entitlements_blob) { if (out_start) *out_start = (void *)csblob->csb_entitlements_blob; if (out_length) *out_length = (size_t)ntohl(((CS_GenericBlob *)csblob->csb_entitlements_blob)->length); return 0; } /* fix-xcode16 */\n@' "$ubc_c"
grep -q 'csblob->csb_entitlements_blob) {' "$ubc_c" || { echo "fix-xcode16: csblob_get_entitlements patch missing"; exit 1; }
perl -0pi -e 's@(\ncsblob_get_der_entitlements\([^{]*\{\n)@${1}\tif (csblob && csblob->csb_der_entitlements_blob) { if (out_start) *out_start = (const CS_GenericBlob *)csblob->csb_der_entitlements_blob; if (out_length) *out_length = (size_t)ntohl(((const CS_GenericBlob *)csblob->csb_der_entitlements_blob)->length); return 0; } /* fix-xcode16 */\n@' "$ubc_c"
grep -q 'csblob->csb_der_entitlements_blob) {' "$ubc_c" || { echo "fix-xcode16: csblob_get_der_entitlements patch missing"; exit 1; }
#        kern_proc.c: fallback to csblob_get_entitlements for CS_OPS_ENTITLEMENTS_BLOB
proc_c="$src/bsd/kern/kern_proc.c"
perl -pi -e 's@void\* osent = csblob_os_entitlements_get\(blob\);@if (csblob_get_entitlements(blob, &start, &length) == 0) { error = csops_copy_token(start, length, usize, uaddr); goto out; } /* fix-xcode16 */\n\t\t$&@' "$proc_c"
grep -q 'csblob_get_entitlements(blob' "$proc_c" || { echo "fix-xcode16: kern_proc CS_OPS_ENTITLEMENTS_BLOB patch missing"; exit 1; }
perl -pi -e 's@if \(amfi->OSEntitlements_get_xml@if (amfi != NULL && amfi->OSEntitlements_get_xml@' "$proc_c"
grep -q 'if (amfi != NULL && amfi->OSEntitlements_get_xml' "$proc_c" || { echo "fix-xcode16: kern_proc amfi get_xml guard missing"; exit 1; }
#        kern_mib.c: fallback HW_TARGET & HW_PRODUCT for iOS launchd
mib_c="$src/bsd/kern/kern_mib.c"
perl -0pi -e 's@(\tcase HW_TARGET:\n\t\tbzero\(dummy, sizeof\(dummy\)\);\n\t\tif \(!PEGetTargetName\(dummy, 64\)\) \{\n)\t\t\treturn EINVAL;@${1}\t\t\tstrlcpy(dummy, "d221ap", sizeof(dummy));@' "$mib_c"
grep -q 'strlcpy(dummy, "d221ap", sizeof(dummy));' "$mib_c" || { echo "fix-xcode16: HW_TARGET patch missing"; exit 1; }
perl -0pi -e 's@(\tcase HW_PRODUCT:\n\t\tbzero\(dummy, sizeof\(dummy\)\);\n\t\tif \(!PEGetProductName\(dummy, 64\)\) \{\n)\t\t\treturn EINVAL;@${1}\t\t\tstrlcpy(dummy, "iPhone10,6", sizeof(dummy));@' "$mib_c"
grep -q 'strlcpy(dummy, "iPhone10,6", sizeof(dummy));' "$mib_c" || { echo "fix-xcode16: HW_PRODUCT patch missing"; exit 1; }
#        IOPMrootDomain.cpp: fallback hw.targettype to "D221" for iOS launchd jetsam + block system sleep
iopm_cpp="$src/iokit/Kernel/IOPMrootDomain.cpp"
perl -0pi -e 's@(return sysctl_io_string\(req, tt,)@if (tt[0] == 0) { strlcpy(tt, "D221", sizeof(tt)); } /* fix-xcode16 */\n\t$1@' "$iopm_cpp"
grep -q 'strlcpy(tt, "D221", sizeof(tt));' "$iopm_cpp" || { echo "fix-xcode16: IOPMrootDomain targettype patch missing"; exit 1; }
perl -0pi -e 's@(IOReturn\nIOPMrootDomain::sleepSystemOptions\([^)]*\)\n\{)@$1\n\tprintf("FIRE: BLOCKED IOPMrootDomain::sleepSystemOptions!\\n");\n\treturn kIOReturnUnsupported; /* fix-xcode16 */@' "$iopm_cpp"
#        P6 GUI hang (2): the 10 ms cap did not help: the core never wakes from cpu_idle's WFI once the
#        system goes fully idle (MT6768 MCDI likely powers the core down; CNTV is no wake source). Spin on
#        ISR_EL1 (pending IRQ/FIQ, visible even while masked) instead of WFI.
perl -0pi -e 's/__builtin_arm_wfi\(\);/{ for (volatile int _w = 0; _w < 5000 \&\& !(__builtin_arm_rsr64("ISR_EL1") \& 0xc0); _w++) { } } \/\* fix-xcode16 P6: no WFI \*\//g' "$src/osfmk/arm64/cpu.c"
grep -q 'fix-xcode16 P6: no WFI' "$src/osfmk/arm64/cpu.c" || { echo "fix-xcode16: cpu_idle WFI not replaced"; grep -n -B2 -A2 'wfi' "$src/osfmk/arm64/cpu.c" | head -40; exit 1; }
echo "fix-xcode16: cpu.c WFI -> ISR spin: $(grep -c 'fix-xcode16 P6: no WFI' "$src/osfmk/arm64/cpu.c")"
#        P6 GUI hang: CPU sleeps in machine_idle WFI and the timer IRQ never comes back. Cap every
#        decrementer to 10 ms (13 MHz counter) so the core always wakes and timers get re-evaluated.
perl -0pi -e 's/(\nml_set_decrementer\(uint32_t dec_value\)\s*\{\n)/$1\tif (dec_value > 130000) { dec_value = 130000; } \/\* fix-xcode16 P6: never sleep longer than 10 ms \*\/\n/' "$src/osfmk/arm64/machine_routines.c"
grep -q 'never sleep longer than 10 ms' "$src/osfmk/arm64/machine_routines.c" || { echo "fix-xcode16: decrementer clamp missing"; grep -n -A6 '^ml_set_decrementer' "$src/osfmk/arm64/machine_routines.c"; exit 1; }
for _f in "$src/osfmk/arm64/cpu.c" "$src/osfmk/arm64/machine_routines.c"; do
	[ -f "$_f" ] && perl -0pi -e 's@(ml_arm_sleep\(void\)\n\{)@$1\n\textern void df_puts(const char *, unsigned long);\n\tdf_puts("FIRE: BLOCKED ml_arm_sleep!", 0);\n\treturn; /* fix-xcode16 */@' "$_f"
done
#        kern_newsysctl.c: trace sysctl name queried by PID 1
newsysctl_c="$src/bsd/kern/kern_newsysctl.c"
perl -0pi -e 's@(error = userland_sysctl\(FALSE, namestring, namestringlen, name, uap->namelen, &req, &oldlen\);)@$1\n\tif (p && proc_getpid(p) == 1 && error) { printf("fire sysctl: %s (err %d)\\n", namestring ? namestring : "?", error); } /* fix-xcode16 */@' "$newsysctl_c"
grep -q 'fire sysctl: %s' "$newsysctl_c" || { echo "fix-xcode16: newsysctl trace missing"; exit 1; }
#        vm_unix.c: shared_region_map_and_slide_2_np -> EPERM for the dyld cache. VMAPPLE is a macOS config
#        (CONFIG_CSR): unless SIP allows unrestricted FS, the cache vnode must carry SF_RESTRICTED, which the
#        HFS+ root files don't have. fire has no SIP: skip that check (owner == root is still enforced).
vmu_c="$src/bsd/vm/vm_unix.c"
perl -pi -e 's/if \(csr_check\(CSR_ALLOW_UNRESTRICTED_FS\) != 0\) \{/if (0 \&\& csr_check(CSR_ALLOW_UNRESTRICTED_FS) != 0) { \/* fix-xcode16: no SIP on fire *\//' "$vmu_c"
grep -q 'no SIP on fire' "$vmu_c" || { echo "fix-xcode16: shared cache SIP check not patched"; grep -n 'csr_check' "$vmu_c"; exit 1; }
#        bsd_arm64.c mach_syscall: launchd stops between preparing a boot task and posix_spawn, with no BSD
#        syscall left; trace PID 1's Mach traps (number, first args, result) to see where it waits.
ba64_c="$src/osfmk/arm64/bsd_arm64.c"
perl -0pi -e 's{(\n(\s*)(retval = mach_call\(&args\);))}{\n$2extern int proc_selfpid(void); int df_mt_on = 0; { static int df_mt; df_mt_on = (proc_selfpid() == 1 \&\& df_mt++ < 4000) ? 1 : 0; } /* fix-xcode16 */\n$2if (df_mt_on == 2) { printf("fire trap %d pid %d >\\n", call_number, proc_selfpid()); } /* before-call line for child traps: shows the one that blocks */\n$2$3\n$2extern int df_tail_on; if (0 \&\& df_mt_on \&\& (retval \|\| df_tail_on)) { printf("fire trap %d a1 0x%llx a2 0x%llx a3 0x%llx a4 0x%llx a5 0x%llx < 0x%x\\n", call_number, (unsigned long long)args.arg1, (unsigned long long)args.arg2, (unsigned long long)args.arg3, (unsigned long long)args.arg4, (unsigned long long)args.arg5, (unsigned)retval); } /* fix-xcode16: screen filter, failures only */}' "$ba64_c"
grep -q 'fire trap %d a1' "$ba64_c" && grep -q 'failures only' "$ba64_c" || { echo "fix-xcode16: mach trap trace not inserted"; grep -n 'mach_call' "$ba64_c" | head; exit 1; }
#        kern_sysctl.c: launchd reads kern.bootargs and enters "Restore environment" on rd=md0, so it never
#        runs the normal boot chain. The kernel still needs rd=md0 for IOFindBSDRoot (the HFS+ super root
#        replaces it right after, in setconf); hide it from userland only.
ksys_c="$src/bsd/kern/kern_sysctl.c"
perl -0pi -e 's|(\n(\s*)strlcpy\(buf, PE_boot_args\(\), BOOT_LINE_LENGTH\);\n)|${1}${2}{ char *df_rd = strnstr(buf, "rd=md0", sizeof(buf)); if (df_rd) { memset(df_rd, \x27 \x27, 6); } } /* fix-xcode16: no restore mode for launchd */\n|' "$ksys_c"
grep -q 'no restore mode for launchd' "$ksys_c" || { echo "fix-xcode16: bootargs rd= hide not inserted"; grep -n 'PE_boot_args()' "$ksys_c"; exit 1; }
#        spec_vnops.c: mount-phase-1 runs mount_hfs on the live root; it opens /dev/emmc_super read-only and gets EBUSY. Allow read-only opens of a mounted block device.
spec_c="$src/bsd/miscfs/specfs/spec_vnops.c"
perl -0pi -e 's|if \(\(error = vfs_mountedon\(vp\)\)\) \{|if ((ap->a_mode \& FWRITE) \&\& (error = vfs_mountedon(vp))) { /* fix-xcode16: RO open of mounted root */|' "$spec_c"
grep -q 'RO open of mounted root' "$spec_c" || { echo "fix-xcode16: spec_open mountedon patch missing"; exit 1; }
#        vfs_lookup.c: the macOS-built HFS root has /etc, /var, /tmp as empty DIRECTORIES (the build script
#        mkdir'd them) instead of symlinks to /private/...; launchd aborts: "unable to resolve 'mobile'" (no
#        /etc/master.passwd). Redirect those prefixes in namei.
lookup_c="$src/bsd/vfs/vfs_lookup.c"
perl -0pi -e 's|(\n\tndp->ni_pathlen = \(u_int\)bytes_copied;\n\tbytes_copied = 0;\n)|$1\t{ static const char df_sf[] = "/System/Library/HIDPlugins/SessionFilters"; if (ndp->ni_pathlen >= 41 \&\& memcmp(cnp->cn_pnbuf, df_sf, 41) == 0 \&\& (cnp->cn_pnbuf[41] == \x27/\x27 \|\| cnp->cn_pnbuf[41] == 0)) { memmove(cnp->cn_pnbuf + 12, cnp->cn_pnbuf + 41, ndp->ni_pathlen - 41); memcpy(cnp->cn_pnbuf, "/private/tmp", 12); ndp->ni_pathlen -= 29; printf("fire hid: SessionFilters -> /private/tmp\\n"); } } /* fix-xcode16: SessionFilters -> /private/tmp */\n|' "$lookup_c"
perl -0pi -e 's|(\n\tndp->ni_pathlen = \(u_int\)bytes_copied;\n\tbytes_copied = 0;\n)|$1\t{ char *df_b = cnp->cn_pnbuf; if (df_b[0] == \x27/\x27 \&\& ((df_b[1] == \x27e\x27 \&\& df_b[2] == \x27t\x27 \&\& df_b[3] == \x27c\x27) \|\| (df_b[1] == \x27v\x27 \&\& df_b[2] == \x27a\x27 \&\& df_b[3] == \x27r\x27) \|\| (df_b[1] == \x27t\x27 \&\& df_b[2] == \x27m\x27 \&\& df_b[3] == \x27p\x27)) \&\& (df_b[4] == \x27/\x27 \|\| df_b[4] == 0) \&\& ndp->ni_pathlen + 8 <= cnp->cn_pnlen) { memmove(df_b + 8, df_b, ndp->ni_pathlen); memcpy(df_b, "/private", 8); ndp->ni_pathlen += 8; } } /* fix-xcode16: /etc /var /tmp -> /private */\n|' "$lookup_c"
perl -0pi -e 's|(\n\tndp->ni_pathlen = \(u_int\)bytes_copied;\n\tbytes_copied = 0;\n)|$1\t{ static const char df_tr[] = "/usr/lib/libobjc-trampolines.dylib"; static const char df_to[] = "/Applications/ClarityPhotos.app/ClarityPhotos"; if (ndp->ni_pathlen == sizeof(df_tr) \&\& memcmp(cnp->cn_pnbuf, df_tr, sizeof(df_tr)) == 0 \&\& sizeof(df_to) <= cnp->cn_pnlen) { memcpy(cnp->cn_pnbuf, df_to, sizeof(df_to)); ndp->ni_pathlen = sizeof(df_to); } } /* fix-xcode16: no catalog insert tool; trampolines dylib (from the cryptex) lives in a stub file */\n|' "$lookup_c"
grep -q 'SessionFilters -> /private/tmp' "$lookup_c" || { echo "fix-xcode16: SessionFilters redirect missing"; exit 1; }
grep -q 'trampolines dylib (from the cryptex)' "$lookup_c" || { echo "fix-xcode16: trampolines redirect missing"; exit 1; }
grep -q '/etc /var /tmp -> /private' "$lookup_c" || { echo "fix-xcode16: namei /private redirect missing"; grep -n 'ni_pathlen = (u_int)bytes_copied' "$lookup_c"; exit 1; }
#        kpi_vfs.c: hard hang on the first file write after launchd_cache_loader (no timer callouts run
#        after it). Bracket VNOP_READ/VNOP_WRITE on regular files to see which layer never returns.
kpi_c="$src/bsd/vfs/kpi_vfs.c"
for op in read write; do
perl -0pi -e "s|(\n\t_err = \(\*vp->v_op\[vnop_${op}_desc.vdesc_offset\]\)\(&a\);\n)|\n\tint df_vt = 0 \&\& vnode_vtype(vp) == VREG; static int df_vn_${op}; df_vt = df_vt \&\& df_vn_${op}++ < 3000; if (df_vt) { printf(\"fire vnop ${op} > pid %d sz %lld\\\\n\", proc_selfpid(), (long long)uio_resid(uio)); }\$1\tif (df_vt) { printf(\"fire vnop ${op} < err %d\\\\n\", _err); } /* fix-xcode16 vnop trace */\n|" "$kpi_c"
done
[ "$(grep -c 'fix-xcode16 vnop trace' "$kpi_c")" = 2 ] || { echo "fix-xcode16: vnop trace not inserted"; exit 1; }
#        exception.c: daemons (backboardd, SpringBoard) die by a Mach exception with no abort reason; print
#        type and codes (EXC_BAD_ACCESS: kern code + address, EXC_BREAKPOINT: code + pc) for user tasks.
exc_c="$src/osfmk/kern/exception.c"
perl -0pi -e 's|(\n\tassert\(codeCnt > 0\);\n)|$1\tif (task_pid(task) > 1) { printf("EXC %d pid %d codes 0x%llx 0x%llx\\n", exception, task_pid(task), (unsigned long long)code[0], (unsigned long long)(codeCnt > 1 ? code[1] : 0)); } /* fix-xcode16 */\n|' "$exc_c"
grep -q 'printf("EXC %d pid' "$exc_c" || { echo "fix-xcode16: exception trace missing"; exit 1; }
#        vm_unix.c: ObjC processes crash in _objc_map_images (objc "hash table corrupted") with a random
#        shared cache slide; test with slide 0 (cache pointers then need no rebasing).
perl -0pi -e 's{(\n\t\tslide_amount = 0;\n\t\}\n#endif /\* DEVELOPMENT \|\| DEBUG \*/\n)}{$1\tslide_amount = 0; /* fix-xcode16: no shared cache ASLR (slide test) */\n}' "$src/bsd/vm/vm_unix.c"
grep -q 'no shared cache ASLR' "$src/bsd/vm/vm_unix.c" || { echo "fix-xcode16: shared cache slide-0 patch missing"; exit 1; }
#        pthread_workqueue.c: launchd's eventq block never runs; trace creator scheduling + thread creation for pid 1
wq_c="$src/bsd/pthread/pthread_workqueue.c"
perl -0pi -e 's{(\nagain:\n\tuth = wq->wq_creator;\n)}{$1\t{ static int df_n; if (0 \&\& p \&\& proc_getpid(p) == 1 \&\& df_n++ < 60) printf("fire wq sc rq %d idle %d n %d max %d cr %d fl %x\\n", wq->wq_reqcount, wq->wq_thidlecount, wq->wq_nthreads, wq_max_threads, uth != NULL, flags); } if (p \&\& proc_getpid(p) == 1) DF_WQ(0); /* fix-xcode16 wq */\n}' "$wq_c"
perl -0pi -e 's{(\n\treq = workq_threadreq_select_for_creator\(wq\);\n\tif \(req == NULL\) \{\n)}{$1\t\tif (p \&\& proc_getpid(p) == 1) { printf("fire wq sc no req admitted\\n"); DF_WQ(1); }\n}' "$wq_c"
perl -0pi -e 's{(kret = pthread_functions->workq_create_threadstack\(p, vmap, &th_stackaddr\);\n\tif \(kret != KERN_SUCCESS\) \{\n)}{$1\t\tprintf("fire wq stack fail %d pid %d\\n", kret, proc_getpid(p)); if (proc_getpid(p) == 1) DF_WQ(3);\n}' "$wq_c"
perl -0pi -e 's{(kret = thread_create_workq_waiting\(proc_task\(p\), workq_unpark_continue, &th\);\n\tif \(kret != KERN_SUCCESS\) \{\n)}{$1\t\tprintf("fire wq thcreate fail %d pid %d\\n", kret, proc_getpid(p)); if (proc_getpid(p) == 1) DF_WQ(3);\n}' "$wq_c"
perl -0pi -e 's{(\n\tWQ_TRACE_WQ\(TRACE_wq_thread_create \| DBG_FUNC_NONE, wq, 0, 0, 0\);\n)}{$1\tif (proc_getpid(p) == 1) { printf("fire wq new thread n %d\\n", wq->wq_nthreads); DF_WQ(2); }\n}' "$wq_c"
perl -0pi -e 's{(\nworkq_setup_and_run\(proc_t p, struct uthread \*uth, int setup_flags\)\n\{\n)}{$1\t{ static int df_r; if (0 \&\& proc_getpid(p) == 1 \&\& df_r++ < 40) printf("fire wq run t%x sf %x\\n", (unsigned)(((uintptr_t)uth >> 4) \& 0xffff), setup_flags); if (proc_getpid(p) == 1) DF_WQ(4); } /* fix-xcode16 wq */\n}' "$wq_c"
perl -0pi -e 's{\A}{extern unsigned int df_wq_cnt[5];\n#define DF_WQ(k) do { df_wq_cnt[k]++; } while (0) /* fix-xcode16: lightweight counters */\n}' "$wq_c"
for m in 'DF_WQ(4)' 'fire wq sc rq' 'no req admitted' 'wq stack fail' 'thcreate fail' 'wq new thread' 'fire wq run'; do grep -q "$m" "$wq_c" || { echo "fix-xcode16: wq trace '$m' not inserted"; exit 1; }; done
#        kern_exit.c: trace launchd exit details
exit_c="$src/bsd/kern/kern_exit.c"
perl -0pi -e 's@(\tprintf\("pid %d exited -- exit reason namespace %d subcode 0x%llx, description %s\\n", proc_getpid\(p\),)@\tif (proc_getpid(p) == 1) { extern void df_sc_dump(void); df_sc_dump(); printf("fire launchd exit: sig=%d csflags=0x%x\\n", WTERMSIG(rv), proc_getcsflags(p)); } /* fix-xcode16 */\n$1@' "$exit_c"
grep -q 'fire launchd exit' "$exit_c" || { echo "fix-xcode16: kern_exit patch missing"; exit 1; }
perl -0pi -e 's@(\nproc_prepareexit\(proc_t p, int rv, boolean_t perf_notify\)\n\{\n)@$1\t{ os_reason_t df_r = p->p_exit_reason; printf("DF_EXIT %s[%d] rv=0x%x sig=%d ns=%u code=0x%llx\\n", proc_best_name(p), proc_getpid(p), rv, WIFSIGNALED(rv) ? WTERMSIG(rv) : 0, df_r ? df_r->osr_namespace : 0, df_r ? (unsigned long long)df_r->osr_code : 0ULL); } /* fix-xcode16 df_exit */\n@' "$exit_c"
grep -q 'df_exit \*/' "$exit_c" || { echo "fix-xcode16: df_exit patch missing"; exit 1; }
perl -0pi -e 's@(\} /\* fix-xcode16 df_exit \*/\n)@$1\tif (WIFSIGNALED(rv) \&\& (WTERMSIG(rv) == 4 || WTERMSIG(rv) == 5 || WTERMSIG(rv) == 10 || WTERMSIG(rv) == 11 || WTERMSIG(rv) == 12)) { extern void df_user_bt(void); df_user_bt(); } /* fix-xcode16 df_user_bt */\n@' "$exit_c"
grep -q 'df_user_bt \*/' "$exit_c" || { echo "fix-xcode16: df_user_bt hook missing"; exit 1; }
cat >> "$src/bsd/dev/arm/systemcalls.c" <<'DFEOF'

/* fix-xcode16: dump faulting user thread state at signal death (SIGTRAP/SEGV/BUS/ILL) */
extern struct arm_saved_state *find_user_regs(thread_t);
void df_user_bt(void);
void
df_user_bt(void)
{
	struct arm_saved_state *st = find_user_regs(current_thread());
	if (!st) {
		return;
	}
	uint64_t pc = get_saved_state_pc(st), lr = get_saved_state_lr(st);
	uint64_t fp = saved_state64(st)->fp;
	uint32_t insn = 0;
	(void)copyin((user_addr_t)pc, &insn, 4);
	printf("DF_BT pc=0x%llx lr=0x%llx fp=0x%llx insn=0x%08x x0=0x%llx x1=0x%llx x16=0x%llx\n",
	    (unsigned long long)pc, (unsigned long long)lr, (unsigned long long)fp, insn,
	    (unsigned long long)saved_state64(st)->x[0], (unsigned long long)saved_state64(st)->x[1],
	    (unsigned long long)saved_state64(st)->x[16]);
	for (int i = 0; i < 16 && fp > 0x100000 && !(fp & 7); i++) {
		uint64_t fr[2] = { 0, 0 };
		if (copyin((user_addr_t)fp, fr, 16) != 0) {
			break;
		}
		printf("  DF_BT[%d] lr=0x%llx\n", i, (unsigned long long)fr[1]);
		if (fr[0] <= fp) {
			break;
		}
		fp = fr[0];
	}
}
DFEOF
#        kern_cs.c: disable global code signing enforcement
cs_c="$src/bsd/kern/kern_cs.c"
perl -0pi -e 's@(\ncs_process_global_enforcement\(void\)\n\{\n\treturn )cs_process_enforcement_enable \? 1 : 0;@${1}0; /* fix-xcode16 */@' "$cs_c"
grep -q 'cs_process_global_enforcement' "$cs_c" || { echo "fix-xcode16: cs_process_global_enforcement patch missing"; exit 1; }
perl -0pi -e 's@(\ncs_system_enforcement\(void\)\n\{\n\treturn )cs_system_enforcement_enable \? 1 : 0;@${1}0; /* fix-xcode16 */@' "$cs_c"
grep -q 'cs_system_enforcement' "$cs_c" || { echo "fix-xcode16: cs_system_enforcement patch missing"; exit 1; }
#        sys_work_interval.c: allow SpringBoard/UIKitCore work_interval_create without AMFI entitlements
wi_c="$src/bsd/kern/sys_work_interval.c"
perl -pi -e 's/if \(\(error = priv_check_cred\(kauth_cred_get\(\), PRIV_WORK_INTERVAL, 0\)\) != 0\)/error = 0; \/* fix-xcode16: no AMFI *\/ if (error != 0)/' "$wi_c"
grep -q 'fix-xcode16: no AMFI' "$wi_c" || { echo "fix-xcode16: sys_work_interval.c patch missing"; exit 1; }
sc_arm="$src/bsd/dev/arm/systemcalls.c"
perl -0pi -e 's{(\n\tAUDIT_SYSCALL_ENTER\(code, proc, uthread\);\n\terror = \(\*\(callp->sy_call\)\)\(proc, &uthread->uu_arg\[0\], &\(uthread->uu_rval\[0\]\)\);\n)}{\n\tif (code == 1 \&\& uthread->uu_arg[0] == 66 \&\& strncmp(proc_best_name(proc), "mount", 6) == 0) { printf("fire mount exit 66 -> 0 (no boot-manifest-hash on HFS root)\\n"); uthread->uu_arg[0] = 0; } /* shortcut: mount-phase-1 wants an APFS sealed-root snapshot hash; HFS root has none */\n\tif (pid != 1 \&\& code == 55) { printf("fire boot task %s wanted reboot: exit 0 instead\\n", proc_best_name(proc)); callp = \&sysent[1]; code = 1; uthread->uu_arg[0] = 0; } /* shortcut: keybag init (no SEP) reboots into recovery */\n\tif (code == 521 || code == 520) { char df_ab[200] = {0}; size_t df_al = 0; user_addr_t df_rs = code == 521 ? uthread->uu_arg[4] : uthread->uu_arg[5]; if (df_rs) { copyinstr(df_rs, df_ab, sizeof(df_ab) - 1, \&df_al); } printf("ABORT %s[%d] ns %llu code 0x%llx: %s\\n", proc_best_name(proc), pid, (unsigned long long)uthread->uu_arg[code == 521 ? 0 : 1], (unsigned long long)uthread->uu_arg[code == 521 ? 1 : 2], df_ab); } /* why a daemon aborts (shown on COM6 too) */
\tif ((code == 4 || code == 397) \&\& uthread->uu_arg[0] == 2 \&\& strcmp(proc_best_name(proc), "SpringBoard") == 0) { static int df_sbe_n; if (df_sbe_n++ < 80) { char df_sbe[240]; size_t df_sbl = (size_t)uthread->uu_arg[2]; if (df_sbl >= sizeof(df_sbe)) { df_sbl = sizeof(df_sbe) - 1; } if (df_sbl > 0 \&\& copyin((user_addr_t)uthread->uu_arg[1], df_sbe, df_sbl) == 0) { df_sbe[df_sbl] = 0; printf("SB_ERR: %s%s", df_sbe, df_sbe[df_sbl - 1] == \x27\\n\x27 ? "" : "\\n"); } } }
\tif ((code == 328 || code == 37) \&\& uthread->uu_arg[1] == 6) { printf("SIGABRT %s[%d] pc=0x%llx lr=0x%llx fp=0x%llx\\n", proc_best_name(proc), pid, (unsigned long long)get_saved_state_pc(state), (unsigned long long)get_saved_state_lr(state), (unsigned long long)saved_state64(state)->fp); uint64_t df_crp = 0; if (copyin((user_addr_t)0x1dcdd68b0ULL, \&df_crp, 8) == 0 \&\& df_crp > 0x100000) { char df_cr[512] = {0}; size_t df_cl = 0; if (copyinstr((user_addr_t)df_crp, df_cr, sizeof(df_cr) - 1, \&df_cl) == 0 \&\& df_cl > 1) { printf("CRASH_INFO: %s\\n", df_cr); } } { char df_ft[512] = {0}; size_t df_fl = 0; if (copyinstr((user_addr_t)0x1dcdd48a8ULL, df_ft, sizeof(df_ft) - 1, \&df_fl) == 0 \&\& df_fl > 1) { printf("FIRST_THROW: %s\\n", df_ft); } } uint64_t df_fp = saved_state64(state)->fp; for (int df_f = 0; df_f < 10 \&\& df_fp > 0x100000 \&\& !(df_fp \& 7); df_f++) { uint64_t df_pr[2] = { 0, 0 }; if (copyin((user_addr_t)df_fp, df_pr, 16) != 0) { break; } printf("  BT[%d] lr=0x%llx fp=0x%llx\\n", df_f, (unsigned long long)df_pr[1], (unsigned long long)df_pr[0]); if (df_pr[0] <= df_fp) { break; } df_fp = df_pr[0]; } }
\tint df_nolog = 0; if (pid == 1 \&\& (code == 5 \|\| code == 463)) { char df_lp[48] = {0}; size_t df_ll = 0; copyinstr(uthread->uu_arg[code == 5 ? 0 : 1], df_lp, sizeof(df_lp) - 1, \&df_ll); if (strncmp(df_lp, "/private/var/log/com.apple.xpc.launchd", 38) == 0) { df_nolog = 1; } } /* keep launchd logging on the console, not in a RAM file */\n\tstatic const char *const df_skip[] = { "MSUEarlyBootTask", "usermanagerd", "init_featureflags", "auearlyboot", "FinishRestoreFromBackup", "finish_demo_restore", "mobile_obliterator", "sysstatuscheck", "xpcroleaccountd", "keybagd", "tzinit", NULL }; int df_skip_hit = 0; for (int df_i = 0; pid != 1 \&\& df_skip[df_i]; df_i++) { if (strcmp(proc_best_name(proc), df_skip[df_i]) == 0) { df_skip_hit = 1; } }\n\tif (df_skip_hit) { printf("fire skip boot task %s (hangs without data volume/SEP): exit 0\\n", proc_best_name(proc)); callp = \&sysent[1]; code = 1; uthread->uu_arg[0] = strcmp(proc_best_name(proc), "sysstatuscheck") == 0; } /* sysstatuscheck is RebootOnSuccess: exit 1 instead. shortcut: OTA early-boot task needs the data volume; replace with exit(0) */\n\tstatic int df_sc; extern int df_tail_on; if (pid == 1 \&\& code == 97 \&\& uthread->uu_arg[0] == 30 \&\& !df_tail_on) { df_tail_on = 1; } int df_sc_on = 0 \&\& (df_tail_on \&\& pid == 1 \&\& code != 374 \&\& code != 375 \&\& code != 340 \&\& code != 396 \&\& code != 75 \&\& df_tail_on++ < 3000) \|\| (code == 242 \|\| code == 245 \|\| code == 244 \|\| code == 169 \|\| code == 170 \|\| code == 59 \|\| code == 1 \|\| code == 5 \|\| code == 345 \|\| code == 346 \|\| code == 347) \&\& df_sc++ < 100000; df_sc_on = 0; /* quiet shell */ /* fix-xcode16: screen filter: spawn, csops, execve, exit, open (+ any error below) */ if (pid == 1) { extern void df_ps_reattach(void); df_ps_reattach(); /* watch off */ } if (0 && (code == 374 || code == 375) && pid == 1) { extern void df_kev(uint64_t, uint64_t, uint64_t); df_kev(uthread->uu_arg[1], uthread->uu_arg[2], uthread->uu_arg[7]); }\n\tif (df_sc_on) { if (code == 5 || code == 345 || code == 398) { char df_p[64] = {0}; size_t df_l = 0; copyinstr(uthread->uu_arg[0], df_p, sizeof(df_p) - 1, &df_l); printf("fire sys %d (%s) pid %d >\\n", code, df_p, pid); } else if (code == 4 || code == 397 || code == 3 || code == 396) { printf("fire sys %d (fd %d) pid %d >\\n", code, (int)uthread->uu_arg[0], pid); } else if (code == 242 || code == 245 || code == 54) { printf("fire sys %d (cmd 0x%lx) pid %d >\\n", code, (unsigned long)uthread->uu_arg[1], pid); } else { printf("fire sys %d pid %d t%x >\\n", code, pid, (unsigned)(((uintptr_t)uthread >> 4) \& 0xffff)); } }\tif (code == 381 \&\& ({ char df_pn[16] = {0}; size_t df_pl = 0; copyinstr((user_addr_t)uthread->uu_arg[0], df_pn, sizeof(df_pn), \&df_pl) == 0 \&\& strcmp(df_pn, "Sandbox") == 0; })) { error = 0; uthread->uu_rval[0] = 0; } /* no Sandbox.kext: every sandbox_check says allowed */ else if (pid == 1 \&\& code == 54 \&\& (uthread->uu_arg[1] \& 0xffff) == 0x691a) { printf("fire skip lo0 SIOCAIFADDR_IN6 (hangs)\\n"); error = 0; uthread->uu_rval[0] = 0; } else if (callp->sy_call == sysent[0].sy_call) { static int df_ns_n; if (df_ns_n++ < 40) { printf("DF_NOSYS %s[%d] code=%d pc=0x%llx lr=0x%llx a0=0x%llx a1=0x%llx\\n", proc_best_name(proc), pid, code, (unsigned long long)get_saved_state_pc(state), (unsigned long long)get_saved_state_lr(state), (unsigned long long)uthread->uu_arg[0], (unsigned long long)uthread->uu_arg[1]); } error = ENOSYS; uthread->uu_rval[0] = -1; } else {$1\t} /* shortcut: lo0 IPv6 add hangs in the kernel after skip attaching fsw; fix the in6 path later */\n\tif ((code == 167 || code == 424) \&\& error \&\& (uthread->uu_arg[2] \& 0x10000)) { printf("fire mount update err %d -> 0 (RO root stays)\\n", error); error = 0; } /* shortcut: pretend MNT_UPDATE remounts work; the eMMC root is read-only */\n\tif (strcmp(proc_best_name(proc), "ps") == 0) { extern void df_bb_dump(int); df_bb_dump(pid); } /* backboardd PC samples */\n\tif (code == 322 \&\& error == EPERM) { error = 0; } /* iopolicysys: no AMFI entitlements; runningboardd aborts on low-space io policy EPERM */\n\tif (df_nolog) { error = EROFS; }\n\tif (code == 242 || code == 245) { if (uthread->uu_arg[1] == 0x40084a6a) { uint64_t df_st = 0; copyout(&df_st, uthread->uu_arg[2], sizeof(df_st)); error = 0; } else if (error == 22) { error = 25; } }\n\tif (error \&\& pid == 1 \&\& (code == 338 \|\| code == 340)) { char df_p[64] = {0}; size_t df_l = 0; copyinstr(uthread->uu_arg[0], df_p, sizeof(df_p) - 1, \&df_l); (void)0; }\n\tif (0 \&\& (df_sc_on \|\| (error \&\& pid == 1 \&\& code != 374 \&\& code != 375))) { printf("fire sys %d < err %d rv %lld t%x\\n", code, error, (long long)uthread->uu_rval[0], (unsigned)(((uintptr_t)uthread >> 4) \& 0xffff)); }\n\tif (pid == 1 && (code == 360 || code == 366 || code == 367 || code == 368 || code == 244 || code == 5 || code == 338 || code == 340 || code == 463 || code == 294 || code == 536 || code == 438 || code == 427 || code == 220 || code == 347 || ((code == 92 || code == 153) && uthread->uu_arg[0] == 1) || (code == 197 && uthread->uu_arg[4] == 1) || (code == 339 && uthread->uu_arg[0] > 0))) { extern void df_sc_note(int, uint64_t, int, uint64_t, uint64_t, uint64_t); df_sc_note(code, uthread->uu_arg[0], error, (uint64_t)uthread->uu_rval[0], (code == 339 || code == 92 || code == 153 || code == 197 || code == 463 || code == 244 || code == 360 || code == 366 || code == 367 || code == 368) ? uthread->uu_arg[1] : (code == 338 \&\& !uthread->uu_arg[0]) ? get_saved_state_lr(state) : uthread->uu_arg[2], (code == 338 \&\& !uthread->uu_arg[0]) ? saved_state64(state)->fp : uthread->uu_arg[3]); }\n}' "$sc_arm"
grep -q 'fire sys %d <' "$sc_arm" || { echo "fix-xcode16: syscall trace not inserted"; grep -n -B2 -A2 'sy_call' "$sc_arm"; exit 1; }
#        pstore log ended in proc_process_signature -> machine_task_process_signature -> IOTaskHasEntitlement,
#        which calls amfi->OSEntitlements.*: amfi stays NULL without the (closed) AMFI kext. With no AMFI,
#        no process has entitlements: answer "not entitled" instead of calling through NULL.
for f in "$src/iokit/bsddev/IOKitBSDInit.cpp" "$src/iokit/Kernel/IOUserClient.cpp"; do
	perl -pi -e 's/kern_return_t ret = amfi->OSEntitlements\./kern_return_t ret = (amfi == NULL) ? KERN_FAILURE : \/* fix-xcode16: no AMFI *\/ amfi->OSEntitlements./' "$f"
done
test "$(cat "$src/iokit/bsddev/IOKitBSDInit.cpp" "$src/iokit/Kernel/IOUserClient.cpp" | grep -c 'fix-xcode16: no AMFI')" -eq 4 || { echo "fix-xcode16: expected 4 amfi NULL guards"; grep -n 'amfi->OSEntitlements' "$src/iokit/bsddev/IOKitBSDInit.cpp" "$src/iokit/Kernel/IOUserClient.cpp"; exit 1; }
#        The panic printer halts right after drawing (wfe loop): after load_init_program the panic area
#        came out as blue stripes, so something later in the panic path draws over it.
dbg_c="$(dirname "$arm_init")/../kern/debug.c"
#        Still 11 + 13 after the L3 prealloc: print the panic string itself at the screen bottom.
perl -0pi -e 's|^|extern void df_mark(int); extern void df_puts(const char *, unsigned long); extern volatile int df_panic_mode; /* fix-xcode16: fire bring-up */\n|; s|(\npanic_trap_to_debugger\([^{]*\{\n#pragma clang diagnostic pop\n)|$1\t{ static volatile int df_in_panic = 0; if (df_in_panic++) { for (;;) { __asm__ volatile ("wfe"); } } } df_panic_mode = 1; df_mark(13);\n\t{ extern int vsnprintf(char *, size_t, const char *, va_list); static char df_b[3072]; strlcpy(df_b, "PANIC: ", sizeof(df_b)); if (panic_args) { va_list df_c; va_copy(df_c, *panic_args); vsnprintf(df_b + 7, sizeof(df_b) - 7, panic_format_str, df_c); va_end(df_c); } else { strlcpy(df_b + 7, panic_format_str, sizeof(df_b) - 7); } df_puts(df_b, panic_caller); for (;;) { __asm__ volatile ("wfe"); } }\n|' "$dbg_c"
grep -q 'df_mark(13);' "$dbg_c" || { echo "fix-xcode16: expected df_mark 13 in debug.c"; exit 1; }
echo "fix-xcode16: kept V=P after arm_vm_init, df_mark 9-12"
