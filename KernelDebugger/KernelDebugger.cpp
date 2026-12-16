//
//  KernelDebugger.cpp
//  KernelDebugger
//
//  Created by hg13 on 30/05/1447 AH.
//

#include "KernelDebugger.h"
#include <Headers/kern_api.hpp>
#include <Headers/kern_cpu.hpp>
#include <Headers/plugin_start.hpp>
#include <IOKit/IOTimerEventSource.h>
#include <Headers/kern_patcher.hpp>
#include <Headers/kern_file.hpp>
#include <sys/mount.h>
#include <sys/vnode.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/hidsystem/IOLLEvent.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <stdarg.h>
#include <kern/thread_call.h>

typedef OSDictionary * (*copyLoadedKextInfoFunc)(OSArray * kextIdentifiers, OSArray * infoKeys);
static copyLoadedKextInfoFunc gcopyLoadedKextInfo = nullptr;

// Panic reset hook: let the kernel format the panic, then force a reset instead of hanging
static bool gPanicHookEnabled = false; // enabled via -krnldbgpanicreset

typedef void (*haltAllCpusFunc)(int) __attribute__((noreturn));
static haltAllCpusFunc origHaltAllCpus = nullptr;
typedef void (*PEHaltRestartFunc)(unsigned int);
static PEHaltRestartFunc origPEHaltRestart = nullptr;
static _Atomic(uint8_t) gPanicResetDone = 0;

// Kernel panic log buffer (debug_buf)
static char **gDebugBufBase = nullptr;
static char **gDebugBufPtr = nullptr;
static char *gLogBuffer = nullptr;

// NVRAM re-save via PESavePanicInfo (EFI SetVariable, panic-safe)
typedef unsigned int (*PESavePanicInfoFunc)(uint8_t *buffer, uint32_t length);
static PESavePanicInfoFunc gPESavePanicInfo = nullptr;
static uint8_t *gAppleEFINVRAMPanicSaved = nullptr; // one-shot guard to clear before re-calling
static const size_t kNVRAMChunkSize = 768;
static const int kNVRAMMaxChunks = 10; // macOS only clears AAPL,PanicInfo0000-0009

class IOHIDSystem;

// Owner-only write; vnode_open ignores O_TRUNC (open() does it), so truncate explicitly
static int krnldbgWriteFile(const char *path, void *buffer, size_t size, bool append) {
	if (append && (!buffer || size == 0)) return 0;
	
	vnode_t vnode = NULLVP;
	vfs_context_t ctxt = vfs_context_create(nullptr);
	if (!ctxt) return ENOMEM;
	
	errno_t err = vnode_open(path, O_WRONLY | O_CREAT | O_NOFOLLOW, 
		S_IRUSR | S_IWUSR, VNODE_LOOKUP_NOFOLLOW, &vnode, ctxt);
	if (err) {
		vfs_context_rele(ctxt);
		return err;
	}
	
	off_t fileSize = 0;
	struct vnode_attr va;
	VATTR_INIT(&va);
	VATTR_WANTED(&va, va_data_size);
	VATTR_WANTED(&va, va_mode);
	if (vnode_getattr(vnode, &va, ctxt) == 0) {
		if (VATTR_IS_SUPPORTED(&va, va_data_size)) fileSize = va.va_data_size;
		// Files from older builds may be group/world accessible
		if (VATTR_IS_SUPPORTED(&va, va_mode) && (va.va_mode & (S_IRWXG | S_IRWXO))) {
			struct vnode_attr sa;
			VATTR_INIT(&sa);
			VATTR_SET(&sa, va_mode, S_IRUSR | S_IWUSR);
			vnode_setattr(vnode, &sa, ctxt);
		}
	}

	if (!append) {
		fileSize = 0;
		struct vnode_attr ta;
		VATTR_INIT(&ta);
		VATTR_SET(&ta, va_data_size, 0);
		err = vnode_setattr(vnode, &ta, ctxt);
	}
	if (!err && buffer && size)
		err = FileIO::writeFileData(buffer, fileSize, size, vnode, ctxt);
	
	errno_t closeErr = vnode_close(vnode, FWASWRITTEN, ctxt);
	vfs_context_rele(ctxt);
	
	return err ? err : closeErr;
}

static int appendBufferToFile(const char *path, void *buffer, size_t size) {
	return krnldbgWriteFile(path, buffer, size, true);
}

static const char *krnldbgoff[] {
    "-krnldbgoff"
};

static const char *krnldbgdebug[] {
    "-krnldbgdebug",
    "-krnldbgkeylog"
};

static const char *krnldbgbeta[] {
    "-krnldbgbeta"
};

static krnldbg Krnldbg;
static void (*origConsoleWrite)(const char *, int) = nullptr;

// Coalesces fragments into timestamped lines; one per CPU for console, one for msgbuf
static const size_t kLineAccumMax = 4096;
struct KrnldbgLineAccum {
	char buf[kLineAccumMax];
	uint32_t pos;
	clock_sec_t secs;
	clock_usec_t usecs;
	bool busy; // same-CPU reentrancy guard (e.g. a panic/NMI while inside the hook)
};
static const int kMaxAccumCPUs = 64;                // MAX_CPUS on x86_64 XNU
static KrnldbgLineAccum *gConsoleAccum = nullptr;   // [kMaxAccumCPUs], allocated alongside the ring buffer
static bool gConsoleCapture = true;                 // record console_write output into the ring

static void krnldbgAccumBytes(KrnldbgLineAccum *a, const char *buf, uint32_t len);
static void krnldbgAccumFlush(KrnldbgLineAccum *a);
static KrnldbgLineAccum *krnldbgCurrentConsoleAccum();
static void krnldbgEchoUnflushedTail(bool othersHalted);

static inline uint8_t krnldbgInb(uint16_t port) {
	uint8_t v;
	asm volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
	return v;
}

static inline void krnldbgOutb(uint16_t port, uint8_t v) {
	asm volatile("outb %0, %1" :: "a"(v), "Nd"(port));
}

// KBD, CF9 and triple-fault steps of Linux native_machine_emergency_restart(); interrupts disabled
__attribute__((noreturn))
static void krnldbgForceHardwareReset() {
	// i8042 pulse reset (no-op on machines without a keyboard controller)
	for (int tries = 0; tries < 10; tries++) {
		for (int i = 0; i < 0x10000 && (krnldbgInb(0x64) & 0x02); i++) IODelay(2);
		IODelay(50);
		krnldbgOutb(0x64, 0xFE);
		IODelay(50);
	}

	// Chipset reset control (Intel ICH/PCH, AMD FCH): SYS_RST, then RST_CPU|FULL_RST
	uint8_t cf9 = krnldbgInb(0xCF9) & ~0x0E;
	krnldbgOutb(0xCF9, cf9 | 0x02);
	IODelay(50);
	krnldbgOutb(0xCF9, cf9 | 0x0E);
	IODelay(100000);

	// Triple fault: any exception with an empty IDT shuts the CPU down and the chipset resets
	struct { uint16_t limit; uint64_t base; } __attribute__((packed)) nullIdt = {0, 0};
	asm volatile("lidt %0; int3" :: "m"(nullIdt));
	for (;;) asm volatile("cli; hlt");
}

// Re-save the full debug_buf to NVRAM after clearing AppleEFINVRAM's one-shot guard
static void krnldbgWritePanicToNVRAM() {
	if (!gPESavePanicInfo || !gDebugBufBase || !gDebugBufPtr) return;
	char *base = *gDebugBufBase;
	char *ptr = *gDebugBufPtr;
	if (!base || !ptr || ptr <= base) return;

	if (gAppleEFINVRAMPanicSaved)
		*gAppleEFINVRAMPanicSaved = 0;

	size_t totalLen = (size_t)(ptr - base);
	if (totalLen > kNVRAMMaxChunks * kNVRAMChunkSize)
		totalLen = kNVRAMMaxChunks * kNVRAMChunkSize;

	gPESavePanicInfo(reinterpret_cast<uint8_t *>(base), (uint32_t)totalLen);
}

// Echo debug_buf contents to serial console and ring buffer before reset.
static void krnldbgEchoPanicLog() {
	if (origConsoleWrite && gDebugBufBase && gDebugBufPtr) {
		char *base = *gDebugBufBase;
		char *ptr = *gDebugBufPtr;
		if (base && ptr && ptr > base) {
			const char *hdr = "\n========== KRNLDBG PANIC LOG ==========\n";
			origConsoleWrite(hdr, (int)strlen(hdr));
			origConsoleWrite(base, (int)(ptr - base));
			const char *ftr = "\n========================================\n";
			origConsoleWrite(ftr, (int)strlen(ftr));
		}
	}

	if (gLogBuffer && gDebugBufBase && gDebugBufPtr) {
		char *base = *gDebugBufBase;
		char *ptr = *gDebugBufPtr;
		if (base && ptr && ptr > base) {
			KrnldbgLineAccum *a = krnldbgCurrentConsoleAccum();
			if (a) {
				krnldbgAccumFlush(a);
				krnldbgAccumBytes(a, "[PANIC]\n", 8);
				krnldbgAccumBytes(a, base, (uint32_t)(ptr - base));
				krnldbgAccumFlush(a);
			}
		}
	}
}

// PEHaltRestartInternal can deadlock in platform panic actions; reset directly on panic types
static void hookedPEHaltRestart(unsigned int type) {
	// kPEPanicRestartCPU = 4, kPEPanicRestartCPUNoCallouts = 9, kPERestartCPU = 1, kPEHaltCPU = 0
	if (type == 4 || type == 9) {
		if (!__c11_atomic_exchange(&gPanicResetDone, 1, __ATOMIC_SEQ_CST)) {
			asm volatile("cli");
			krnldbgWritePanicToNVRAM();
			krnldbgEchoUnflushedTail(true);
			krnldbgEchoPanicLog();
			krnldbgForceHardwareReset();
		}
		// If another CPU already started reset, spin
		while (1) { asm volatile("cli; hlt"); }
	}
	if (origPEHaltRestart)
		origPEHaltRestart(type);
}

// Panic-state globals (XNU debug.c); normal shutdown/reboot also goes through halt_all_cpus
static const char **gDebuggerPanicStr = nullptr;
static unsigned int *gKernelDebuggerEntryCount = nullptr;

static bool krnldbgIsPanicking() {
	return (gDebuggerPanicStr && *gDebuggerPanicStr) ||
	       (gKernelDebuggerEntryCount && *gKernelDebuggerEntryCount > 0);
}

// Hook for _halt_all_cpus — fallback in case PEHaltRestart hook doesn't fire.
__attribute__((noreturn))
static void hookedHaltAllCpus(int halt) {
	if (!krnldbgIsPanicking() && origHaltAllCpus)
		origHaltAllCpus(halt);
	asm volatile("cli");
	if (!__c11_atomic_exchange(&gPanicResetDone, 1, __ATOMIC_SEQ_CST)) {
		krnldbgWritePanicToNVRAM();
		krnldbgEchoUnflushedTail(true);
		krnldbgEchoPanicLog();
	}
	krnldbgForceHardwareReset();
}

// Args passed through opaquely; 8 covers the 7- and 8-arg variants
typedef void (*panicTrapFunc)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
static panicTrapFunc origPanicTrap = nullptr;
static _Atomic(uint8_t) gFirstPanicEchoed = 0;

// First panic: echo tail before nested panics can wedge the halt path
static void hookedPanicTrapToDebugger(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                                      uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7) {
	if (!__c11_atomic_exchange(&gFirstPanicEchoed, 1, __ATOMIC_SEQ_CST)) {
		boolean_t intr = ml_set_interrupts_enabled(FALSE);
		krnldbgEchoUnflushedTail(false);
		ml_set_interrupts_enabled(intr);
	}
	// Tail call keeps this kext out of the panic backtrace
	[[clang::musttail]] return origPanicTrap(a0, a1, a2, a3, a4, a5, a6, a7);
}

// Kernel msgbuf (dmesg); layout per bsd/sys/msgbuf.h
struct KrnldbgMsgBuf {
	int32_t msg_magic;
	int32_t msg_size;
	int32_t msg_bufx; // write position
	int32_t msg_bufr; // read position (used by /dev/klog, not by us)
	char *msg_bufc;
};
static const int32_t kMsgBufMagic = 0x063061;
static KrnldbgMsgBuf **gMsgBufPP = nullptr;        // address of the kernel's msgbufp variable
static bool gMsgBufActive = false;                 // msgbuf capture enabled
static int32_t gMsgReadPos = -1;                   // our read position; -1 = not started (backfill pending)
static char *gMsgLastBufc = nullptr;               // detect buffer replacement / resize
static int32_t gMsgLastSize = 0;
static _Atomic(uint8_t) gInMsgPoll = 0;
static KrnldbgLineAccum gMsgAccum;
static uint32_t gMsgPollMs = 100;                  // override with krnldbgmsgint=<ms>
static uint32_t gMsgPollCurMs = 100;               // adaptive interval, shrinks under log storms
static const uint32_t kMsgPollMinMs = 10;
static IOTimerEventSource *gMsgPollTimer = nullptr;
static void krnldbgPollMsgBuf(bool force = false, bool flushPartial = false);

static bool gFileLoggingEnabled = true;            // disable with -krnldbglogdisable
static char gLogFilePath[256] = "/var/log/krnl.log"; // override with krnldbglogpath=<path>
static uint32_t gFlushIntervalMs = 1000;           // override with krnldbglogint=<ms>
static uint32_t gFlushThreshold = 8192;            // override with krnldbglogthresh=<bytes>
// 64-bit so `pos % size` never hits a wrap discontinuity
static _Atomic(uint64_t) gFlushedPos = 0;          // last flushed writePos (atomic to sync with writer)
static _Atomic(uint64_t) gOldestValidPos = 0;      // oldest data still valid in buffer (tracks overwrites)
static IOWorkLoop *gLogWorkLoop = nullptr;
static IOTimerEventSource *gLogTimer = nullptr;
static IOTimerEventSource *gLogInitTimer = nullptr; // retry timer for early file creation

static const size_t kLogBufMin = 64 * 1024;         // 64KB
static const size_t kLogBufMax = 250 * 1024 * 1024; // 250MB upper bound
static size_t gLogBufSize = 16 * 1024 * 1024;       // initial size 16MB, may grow via boot arg krnldbglogbuf=<KB> or -krnldbglogbig
static _Atomic(uint64_t) gLogWritePos = 0; // monotonically increasing index (wrap via modulo when writing)
static _Atomic(uint64_t) gLogCommitted = 0; // bytes fully written; equals gLogWritePos when no write is in flight
static _Atomic(uint64_t) gLogDropped = 0;  // count of dropped bytes/messages
static _Atomic(uint8_t) gInFlush = 0;      // atomic guard for flush logic (0/1)
static bool gLogReady = false;             // set when file successfully created/writable
static bool gInFileInit = false;           // recursion guard for init attempts
static uint32_t gLogRetryMs = 1500;        // exponential backoff for file creation
static uint32_t gLogInitUptimeSecMin = 5;  // do not attempt file IO before this uptime (configurable)
static uint32_t gFlushErrors = 0;          // consecutive flush write errors
static bool gForcedTmpPath = false;        // boot arg -krnldbglogtmp forces /private/var/tmp path
static bool gOpportunisticFlush = false;   // optional immediate flush on log writes
static _Atomic(bool) gSystemShuttingDown = false;  // set during shutdown/restart to prevent file ops
static IONotifier *gPowerNotifier = nullptr;
static bool gSkipShutdownWait = false;             // cached from -krnldbgskipwait boot arg
static bool gSkipDataTruncation = false;           // cached from -krnldbglogfulldata boot arg
static void krnldbgFlushToFile(bool force);

static IOReturn krnldbgPowerEventHandler(void *target, void *refCon,
                                          UInt32 messageType, IOService *provider,
                                          void *messageArgument, vm_size_t argSize) {
	switch (messageType) {
		case kIOMessageSystemWillPowerOff:
			SYSLOG("krnldbg", "System powering off, disabling file operations");
			__c11_atomic_store(&gSystemShuttingDown, true, __ATOMIC_RELEASE);
			break;
		case kIOMessageSystemWillRestart:
			SYSLOG("krnldbg", "System restarting, disabling file operations");
			__c11_atomic_store(&gSystemShuttingDown, true, __ATOMIC_RELEASE);
			break;
		case kIOMessageSystemWillSleep:
			// Flush any pending data before sleep
			SYSLOG("krnldbg", "System going to sleep, flushing logs to file if needed");
			if (gLogReady && !__c11_atomic_load(&gSystemShuttingDown, __ATOMIC_ACQUIRE)) {
				krnldbgFlushToFile(true);
			}
			break;
	}
	return kIOReturnSuccess;
}
static char gTargetVolumeName[128] = {0};  // target volume name from krnldbglogvol=<name>
static char gTargetBSDName[64] = {0};      // target BSD device from krnldbglogbsd=<diskXsY>
static char gLogFileName[64] = "krnl.log"; // log file name (can be customized)
static char gTargetRelPath[160] = "/krnl.log"; // relative path under target volume
static bool gVolumeSearchActive = false;   // whether we're searching for a volume
static _Atomic(uint32_t) gVolumeSearchAttempts = 0; // number of search passes
static uint32_t gMaxVolumeSearchAttemptsBeforeFallback = 60; // after ~60 timer passes (~progressive seconds) fallback to /private/var/tmp
static bool gStalePlaceholderDetected = false;  // tracks if /Volumes/<target> is a stale directory (not a mount)
static void krnldbgTryInitFile();
static void krnldbgSearchVolume();
static bool krnldbgParseVolumePath(const char *path, char *outVol, size_t outVolSize, char *outRel, size_t outRelSize);

// Keyboard hotkey for IORegistry dump
static bool gHotkeyEnabled = true;                  // disable with -krnldbgnohotkey
static _Atomic(uint64_t) gLastDumpTime = 0;         // debounce timestamp (mach_absolute_time)
static _Atomic(uint8_t) gDumpInProgress = 0;        // prevent concurrent dumps
static char gIORegDumpPath[256] = {0};              // computed from gLogFilePath
static const uint64_t kDumpDebounceNs = 2000000000ULL; // 2 second debounce

// Kextstat dump (Ctrl+Shift+K)
static _Atomic(uint64_t) gLastKextDumpTime = 0;     // debounce for kext dump
static _Atomic(uint8_t) gKextDumpInProgress = 0;    // prevent concurrent kext dumps
static char gKextDumpPath[256] = {0};               // computed from gLogFilePath
static bool gHIDKeyLogEnabled = false;              // cached from boot arg at init

static void krnldbgUpdateIORegDumpPath() {
	if (!gHotkeyEnabled || !gLogFilePath[0]) return;
	const char *lastSlash = strrchr(gLogFilePath, '/');
	if (lastSlash) {
		size_t dirLen = lastSlash - gLogFilePath;
		memcpy(gIORegDumpPath, gLogFilePath, dirLen);
		strlcpy(gIORegDumpPath + dirLen, "/ioreg_dump.txt", sizeof(gIORegDumpPath) - dirLen);
		memcpy(gKextDumpPath, gLogFilePath, dirLen);
		strlcpy(gKextDumpPath + dirLen, "/kextstat_dump.txt", sizeof(gKextDumpPath) - dirLen);
	} else {
		strlcpy(gIORegDumpPath, "/private/var/log/ioreg_dump.txt", sizeof(gIORegDumpPath));
		strlcpy(gKextDumpPath, "/private/var/log/kextstat_dump.txt", sizeof(gKextDumpPath));
	}
}

class IOHIDEventService;
static void (*origDispatchKeyboardEvent)(IOHIDEventService *, unsigned long long,
                                          unsigned, unsigned, unsigned, unsigned) = nullptr;
// Newer IOHIDFamily (Ventura+): extra two UInt8 args before options
static void (*origDispatchKeyboardEvent7)(IOHIDEventService *, unsigned long long,
                                           unsigned, unsigned, unsigned, uint8_t, uint8_t, unsigned) = nullptr;
// Track modifier state (since HID events come separately)
static _Atomic(unsigned) gModifierState = 0;
static void krnldbgTriggerIORegDump();
static void krnldbgScheduleIORegDump();

// HID Usage codes (Keyboard page as 0x07) for hotkey detection
#define kHIDUsage_KeyboardD             0x07
#define kHIDUsage_KeyboardK             0x0E
#define kHIDUsage_KeyboardLeftControl   0xE0
#define kHIDUsage_KeyboardLeftShift     0xE1
#define kHIDUsage_KeyboardRightControl  0xE4
#define kHIDUsage_KeyboardRightShift    0xE5
#define kModCtrl  0x01
#define kModShift 0x02

static const char *kIOHIDFamilyPaths[] { "/System/Library/Extensions/IOHIDFamily.kext/Contents/MacOS/IOHIDFamily" };
static KernelPatcher::KextInfo kIOHIDFamilyInfo { "com.apple.iokit.IOHIDFamily", kIOHIDFamilyPaths, 1, {true}, {}, KernelPatcher::KextInfo::Unloaded };

static const char *kAppleEFINVRAMPaths[] { "/System/Library/Extensions/AppleEFINVRAM.kext/Contents/MacOS/AppleEFINVRAM" };
static KernelPatcher::KextInfo kAppleEFINVRAMInfo { "com.apple.driver.AppleEFINVRAM", kAppleEFINVRAMPaths, 1, {true}, {}, KernelPatcher::KextInfo::Unloaded };

// Append one timestamped line; `data` must not contain NUL (the line sentinel)
static void krnldbgRingAppend(clock_sec_t secs, clock_usec_t usecs, const char *data, uint32_t dataLen) {
	if (!gLogBuffer || !data || dataLen == 0) return;
	char prefix[32];
	int prefixLen = snprintf(prefix, sizeof(prefix), "%llu.%06u ",
		(unsigned long long)secs, (unsigned)usecs);
	if (prefixLen <= 0 || prefixLen >= (int)sizeof(prefix)) return;
	bool addNewline = data[dataLen - 1] != '\n';
	uint64_t len = (uint64_t)prefixLen + dataLen + (addNewline ? 1 : 0);
	uint64_t total = len + 1; // include sentinel
	if (total >= gLogBufSize) return;
	uint64_t start = __c11_atomic_fetch_add(&gLogWritePos, total, __ATOMIC_RELAXED);
	uint64_t endPos = start + total;

	// Advance oldestValid when this write laps unflushed data
	uint64_t oldestValid = __c11_atomic_load(&gOldestValidPos, __ATOMIC_RELAXED);
	
	if (endPos - oldestValid > gLogBufSize) {
		uint64_t newOldest = endPos - (uint64_t)gLogBufSize;

		// Align to next line boundary for clean reading
		uint64_t scanLimit = start; // don't scan into area we're about to write
		uint32_t scanned = 0;
		const uint32_t maxScan = 2048;

		while (newOldest < scanLimit && scanned < maxScan) {
			size_t idx = (size_t)(newOldest % gLogBufSize);
			if (gLogBuffer[idx] == '\0') {
				newOldest++; // move past sentinel
				break;
			}
			newOldest++;
			scanned++;
		}
		
		uint64_t expected = oldestValid;
		while (expected < newOldest) {
			if (__c11_atomic_compare_exchange_weak(&gOldestValidPos, &expected, newOldest, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
				__c11_atomic_fetch_add(&gLogDropped, newOldest - oldestValid, __ATOMIC_RELAXED);
				break;
			}
			// Another writer already advanced it further
			if (expected >= newOldest) break;
		}
	}
	
	uint64_t w = start;
	for (int i = 0; i < prefixLen; ++i, ++w)
		gLogBuffer[w % gLogBufSize] = prefix[i];
	for (uint32_t i = 0; i < dataLen; ++i, ++w)
		gLogBuffer[w % gLogBufSize] = data[i];
	if (addNewline) { gLogBuffer[w % gLogBufSize] = '\n'; ++w; }
	gLogBuffer[w % gLogBufSize] = '\0';
	__c11_atomic_fetch_add(&gLogCommitted, total, __ATOMIC_RELEASE); // publish completion
}

static void krnldbgAccumFlush(KrnldbgLineAccum *a) {
	if (!a || a->pos == 0) return;
	krnldbgRingAppend(a->secs, a->usecs, a->buf, a->pos);
	a->pos = 0;
}

static void krnldbgAccumBytes(KrnldbgLineAccum *a, const char *buf, uint32_t len) {
	if (!a || !buf || !gLogBuffer) return;
	for (uint32_t i = 0; i < len; ++i) {
		char c = buf[i];
		if (c == '\0') continue;
		if (a->pos == 0)
			clock_get_system_microtime(&a->secs, &a->usecs);
		a->buf[a->pos++] = c;
		if (c == '\n' || a->pos >= kLineAccumMax - 1)
			krnldbgAccumFlush(a);
	}
}

// Caller must have interrupts disabled
static KrnldbgLineAccum *krnldbgCurrentConsoleAccum() {
	if (!gConsoleAccum) return nullptr;
	int cpu = cpu_number();
	if (cpu < 0 || cpu >= kMaxAccumCPUs) return nullptr;
	return &gConsoleAccum[cpu];
}

static void krnldbgMsgMarker(const char *text) {
	krnldbgAccumFlush(&gMsgAccum);
	clock_sec_t s; clock_usec_t us;
	clock_get_system_microtime(&s, &us);
	krnldbgRingAppend(s, us, text, (uint32_t)strlen(text));
}

static void krnldbgMsgAccumRange(const char *bufc, int32_t size, int32_t from, int32_t to) {
	if (to >= from) {
		krnldbgAccumBytes(&gMsgAccum, bufc + from, (uint32_t)(to - from));
	} else {
		krnldbgAccumBytes(&gMsgAccum, bufc + from, (uint32_t)(size - from));
		krnldbgAccumBytes(&gMsgAccum, bufc, (uint32_t)to);
	}
}

// Lock-free read; data overwritten between polls is lost (raise msgbuf= or lower krnldbgmsgint)
// force: ignore guard (other CPUs halted); flushPartial: emit unterminated last line
static void krnldbgPollMsgBuf(bool force, bool flushPartial) {
	if (!gMsgBufActive || !gMsgBufPP || !gLogBuffer) return;
	if (__c11_atomic_exchange(&gInMsgPoll, 1, __ATOMIC_ACQUIRE) && !force) return;

	KrnldbgMsgBuf *mb = *(KrnldbgMsgBuf * volatile *)gMsgBufPP;
	if (mb && mb->msg_magic == kMsgBufMagic && mb->msg_size > 0 && mb->msg_bufc) {
		char *bufc = mb->msg_bufc;
		int32_t size = mb->msg_size;
		int32_t x = *(volatile int32_t *)&mb->msg_bufx;
		if (x >= 0 && x < size) {
			if (gMsgReadPos < 0) {
				// First read: backfill since boot (unwritten zero bytes are skipped)
				char hdr[160];
				snprintf(hdr, sizeof(hdr), "=== krnldbg: kernel message buffer backfill (%d byte buffer; first "
				         "column is capture time, [bracketed] is the kernel's original timestamp) ===", size);
				krnldbgMsgMarker(hdr);
				krnldbgAccumBytes(&gMsgAccum, bufc + x, (uint32_t)(size - x));
				krnldbgAccumBytes(&gMsgAccum, bufc, (uint32_t)x);
				krnldbgMsgMarker("=== krnldbg: end of backfill, live capture follows ===");
			} else if (bufc != gMsgLastBufc || size != gMsgLastSize) {
				krnldbgMsgMarker("=== krnldbg: kernel message buffer was replaced or resized, some messages may be missing ===");
			} else if (x != gMsgReadPos) {
				// full laps are invisible, flag near-laps
				int32_t delta = x >= gMsgReadPos ? x - gMsgReadPos : size - gMsgReadPos + x;
				if (delta > size - size / 4) {
					char m[192];
					snprintf(m, sizeof(m), "=== krnldbg: %d of %d msgbuf bytes written in one poll (%ums), "
					         "messages may have been lost ===", delta, size, gMsgPollCurMs);
					krnldbgMsgMarker(m);
					gMsgPollCurMs = gMsgPollCurMs / 2 < kMsgPollMinMs ? kMsgPollMinMs : gMsgPollCurMs / 2;
				} else if (gMsgPollCurMs < gMsgPollMs && delta < size / 8) {
					gMsgPollCurMs = gMsgPollCurMs * 2 > gMsgPollMs ? gMsgPollMs : gMsgPollCurMs * 2;
				}
				krnldbgMsgAccumRange(bufc, size, gMsgReadPos, x);
			}
			gMsgReadPos = x;
			gMsgLastBufc = bufc;
			gMsgLastSize = size;
		}
	}
	if (flushPartial) krnldbgAccumFlush(&gMsgAccum);
	__c11_atomic_store(&gInMsgPoll, 0, __ATOMIC_RELEASE);
}

static const uint64_t kPanicTailMax = 64 * 1024; // ~6s at 115200 baud
static _Atomic(uint64_t) gTailEchoedPos = 0;     // already echoed by an earlier call
typedef void (*cnputcFunc)(char);
static cnputcFunc gCnputcUnbuffered = nullptr;   // direct UART putc; console_write only queues before debugger entry
static bool gDirectPutcNoCr = false;             // putc doesn't add CR, emit \r\n ourselves

static void krnldbgTailWrite(bool direct, const char *s, uint32_t n) {
	if (!direct) { origConsoleWrite(s, (int)n); return; }
	for (uint32_t i = 0; i < n; i++) {
		if (s[i] == '\n' && gDirectPutcNoCr) gCnputcUnbuffered('\r');
		gCnputcUnbuffered(s[i]);
	}
}

// Echo unflushed ring data to serial; othersHalted=false at first panic
static void krnldbgEchoUnflushedTail(bool othersHalted) {
	if (!gLogBuffer) return;
	bool direct = !othersHalted;
	if (direct && !gCnputcUnbuffered) return; // queued output would be lost, leave it to the halt-time echo
	krnldbgPollMsgBuf(othersHalted, true);
	if (gConsoleAccum) {
		if (othersHalted) {
			for (int i = 0; i < kMaxAccumCPUs; i++)
				if (!gConsoleAccum[i].busy) krnldbgAccumFlush(&gConsoleAccum[i]);
		} else {
			KrnldbgLineAccum *a = krnldbgCurrentConsoleAccum();
			if (a && !a->busy) krnldbgAccumFlush(a);
		}
	}
	if (!direct && !origConsoleWrite) return;

	uint64_t end = __c11_atomic_load(&gLogWritePos, __ATOMIC_ACQUIRE);
	uint64_t start = __c11_atomic_load(&gFlushedPos, __ATOMIC_ACQUIRE);
	uint64_t oldest = __c11_atomic_load(&gOldestValidPos, __ATOMIC_ACQUIRE);
	uint64_t echoed = __c11_atomic_load(&gTailEchoedPos, __ATOMIC_ACQUIRE);
	if (start < oldest) start = oldest;
	bool continued = echoed > start;
	if (continued) start = echoed;
	if (end <= start) return;
	if (end - start > gLogBufSize) start = end - gLogBufSize;
	bool truncated = end - start > kPanicTailMax;
	if (truncated) start = end - kPanicTailMax;
	__c11_atomic_store(&gTailEchoedPos, end, __ATOMIC_RELEASE);
	if (direct) IODelay(50000); // let other CPUs finish draining queued console output

	char hdr[128];
	snprintf(hdr, sizeof(hdr), "\n========== KRNLDBG UNFLUSHED LOG TAIL%s (%llu bytes%s) ==========\n",
	         continued ? " (CONTINUED)" : "", (unsigned long long)(end - start), truncated ? ", truncated" : "");
	krnldbgTailWrite(direct, hdr, (uint32_t)strlen(hdr));

	char chunk[512];
	uint32_t n = 0;
	bool skipPartial = truncated; // start mid-line after truncation, skip to the next sentinel
	for (uint64_t p = start; p < end; ++p) {
		char c = gLogBuffer[p % gLogBufSize];
		if (skipPartial) { if (c == '\0') skipPartial = false; continue; }
		if (c == '\0' || c == (char)0xFF) continue; // sentinels / never-written space
		chunk[n++] = c;
		if (n == sizeof(chunk)) { krnldbgTailWrite(direct, chunk, n); n = 0; }
	}
	if (n) krnldbgTailWrite(direct, chunk, n);

	const char *ftr = "\n========== END UNFLUSHED LOG TAIL ==========\n";
	krnldbgTailWrite(direct, ftr, (uint32_t)strlen(ftr));
}

// Flush accumulated ring buffer data to file (append). Force flush ignores threshold.
static void krnldbgFlushToFile(bool force) {
	krnldbgPollMsgBuf(); // pick up the latest kernel messages before writing
	if (!gFileLoggingEnabled || !gLogReady || !gLogBuffer) return;
	if (!gSkipShutdownWait) {
		if (__c11_atomic_load(&gSystemShuttingDown, __ATOMIC_ACQUIRE)) return;
	}
	if (__c11_atomic_exchange(&gInFlush, 1, __ATOMIC_ACQUIRE)) return;
	
	// Wait for a moment with no write in flight, else a reserved but unfilled slot may hold a stale sentinel
	uint64_t writePos = 0;
	bool settled = false;
	for (int i = 0; i < 1000 && !settled; i++) {
		uint64_t committed = __c11_atomic_load(&gLogCommitted, __ATOMIC_ACQUIRE); // must load before writePos
		writePos = __c11_atomic_load(&gLogWritePos, __ATOMIC_ACQUIRE);
		settled = committed == writePos;
		if (!settled) IODelay(1);
	}
	if (!settled) { __c11_atomic_store(&gInFlush, 0, __ATOMIC_RELEASE); return; } // retry next tick
	uint64_t flushedPos = __c11_atomic_load(&gFlushedPos, __ATOMIC_ACQUIRE);
	uint64_t oldestValid = __c11_atomic_load(&gOldestValidPos, __ATOMIC_ACQUIRE);
	__c11_atomic_thread_fence(__ATOMIC_ACQUIRE);

	if (writePos == flushedPos) { __c11_atomic_store(&gInFlush, 0, __ATOMIC_RELEASE); return; }

	// Start at the later of flushedPos and oldestValid; the difference is a gap
	uint64_t scanStart = flushedPos;
	bool needGapMarker = false;
	uint64_t gapBytes = 0;

	if (oldestValid > flushedPos) {
		needGapMarker = true;
		gapBytes = oldestValid - flushedPos;
		scanStart = oldestValid;
		flushedPos = oldestValid;
		__c11_atomic_store(&gFlushedPos, flushedPos, __ATOMIC_RELEASE);
	}
	
	uint64_t available = writePos - scanStart;
	if (available > gLogBufSize) {
		// This shouldn't happen if oldestValid tracking works, but handle it
		scanStart = writePos - (uint64_t)gLogBufSize;
		uint64_t scanLimit = writePos;
		while (scanStart < scanLimit) {
			size_t idx = (size_t)(scanStart % gLogBufSize);
			if (gLogBuffer[idx] == '\0') { scanStart++; break; }
			scanStart++;
		}
		needGapMarker = true;
		gapBytes += available - (writePos - scanStart);
		__c11_atomic_fetch_add(&gLogDropped, available - (writePos - scanStart), __ATOMIC_RELAXED);
	}

	uint64_t scanEnd = writePos;
	uint64_t cursor = scanStart;
	uint64_t lastComplete = scanStart;
	uint32_t completeLines = 0;
	while (cursor < scanEnd) {
		size_t idx = (size_t)(cursor % gLogBufSize);
		if (gLogBuffer[idx] == '\0') { lastComplete = cursor + 1; completeLines++; }
		cursor++;
	}
	uint32_t completeSpan = (uint32_t)(lastComplete - scanStart);
	if (completeSpan == 0) { __c11_atomic_store(&gInFlush, 0, __ATOMIC_RELEASE); return; }
	if (!force && completeSpan < gFlushThreshold && completeSpan < (gLogBufSize / 2)) { __c11_atomic_store(&gInFlush, 0, __ATOMIC_RELEASE); return; }
	if (completeLines == 0) { __c11_atomic_store(&gInFlush, 0, __ATOMIC_RELEASE); return; }

	char gapMarker[128];
	size_t gapMarkerLen = 0;
	if (needGapMarker) {
		int gl = snprintf(gapMarker, sizeof(gapMarker),
			"*** LOG GAP: %llu bytes were overwritten before flush (raise krnldbglogbufmb) ***\n",
			(unsigned long long)gapBytes);
		if (gl > 0) gapMarkerLen = (size_t)gl < sizeof(gapMarker) ? (size_t)gl : sizeof(gapMarker) - 1;
	}

	// First pass to compute total bytes required
	uint64_t pos = scanStart;
	uint64_t lineStart = scanStart;
	uint32_t totalBytes = (uint32_t)gapMarkerLen;
	while (pos < lastComplete) {
		size_t idx = (size_t)(pos % gLogBufSize);
		if (gLogBuffer[idx] == '\0') {
			uint32_t rawLen = (uint32_t)(pos - lineStart); // excludes sentinel
			totalBytes += rawLen;
			lineStart = pos + 1;
		}
		pos++;
	}
	if (totalBytes == 0) { __c11_atomic_store(&gInFlush, 0, __ATOMIC_RELEASE); return; }
	uint8_t *outBuf = (uint8_t *)IOMalloc(totalBytes);
	if (!outBuf) { __c11_atomic_store(&gInFlush, 0, __ATOMIC_RELEASE); return; } // retried next flush

	uint32_t outPos = 0;
	if (needGapMarker) {
		memcpy(outBuf, gapMarker, gapMarkerLen);
		outPos = (uint32_t)gapMarkerLen;
	}

	// Second pass: copy lines in-order
	pos = scanStart;
	lineStart = scanStart;
	while (pos < lastComplete) {
		size_t idx = (size_t)(pos % gLogBufSize);
		if (gLogBuffer[idx] == '\0') {
			uint32_t rawLen = (uint32_t)(pos - lineStart);
			for (uint32_t i = 0; i < rawLen; ++i) {
				size_t ridx = (size_t)((lineStart + i) % gLogBufSize);
				outBuf[outPos + i] = gLogBuffer[ridx];
			}
			outPos += rawLen;
			lineStart = pos + 1;
		}
		pos++;
	}
	int err = appendBufferToFile(gLogFilePath, outBuf, outPos);
	IOFree(outBuf, totalBytes);
	if (err == 0) {
		__c11_atomic_store(&gFlushedPos, lastComplete, __ATOMIC_RELEASE);
		gFlushErrors = 0;
	} else {
		gFlushErrors++; // not dropped, retried next flush
		if (gFlushErrors >= 3) {
			if ((err == EPERM || err == EACCES || err == ENOENT) && !gForcedTmpPath && strcmp(gLogFilePath, "/private/var/tmp/krnl.log") != 0) {
				SYSLOG("krnldbg", "Flush err %d repeated (%u); switching to tmp path", err, gFlushErrors);
				strlcpy(gLogFilePath, "/private/var/tmp/krnl.log", sizeof(gLogFilePath));
				gForcedTmpPath = true;
				gLogReady = false;
				gFlushErrors = 0;
				// Timer was disabled once the first file became ready
				if (gLogInitTimer) { gLogInitTimer->enable(); gLogInitTimer->setTimeoutMS(250); } else krnldbgTryInitFile();
			}
		}
	}
	__c11_atomic_store(&gInFlush, 0, __ATOMIC_RELEASE);
}

static void krnldbgTryInitFile() {
	if (!gFileLoggingEnabled || gLogReady) return;
	if (!gSkipShutdownWait) {
		if (__c11_atomic_load(&gSystemShuttingDown, __ATOMIC_ACQUIRE)) return;
	}
	if (gInFileInit) return;
	gInFileInit = true;

	// If log path points under /Volumes but volume search isn't active, enable it to avoid
	// creating placeholder directories before the mount is ready.
	if (!gVolumeSearchActive) {
		SYSLOG("krnldbg", "Volume search not yet active, checking if log path '%s' indicates a volume to wait for...", gLogFilePath);
		char parsedVol[sizeof(gTargetVolumeName)] = {0};
		char parsedRel[sizeof(gTargetRelPath)] = {0};
		if (krnldbgParseVolumePath(gLogFilePath, parsedVol, sizeof(parsedVol), parsedRel, sizeof(parsedRel))) {
			strlcpy(gTargetVolumeName, parsedVol, sizeof(gTargetVolumeName));
			strlcpy(gTargetRelPath, parsedRel, sizeof(gTargetRelPath));
			gVolumeSearchActive = true;
		}
	}
	
	if (gVolumeSearchActive) {
		krnldbgSearchVolume();
		if (gVolumeSearchActive) {
			SYSLOG("krnldbg", "Volume '%s' not yet mounted, retrying...", gTargetVolumeName);
			// Use shorter interval during active volume search (2s), not exponential backoff
			if (gLogInitTimer) gLogInitTimer->setTimeoutMS(2000);
			gInFileInit = false;
			return;
		}
	}
	
	// Use nullptr with size 0 to just ensure file exists without writing data.
	int err = FileIO::writeBufferToFile(gLogFilePath, nullptr, 0, O_CREAT | FWRITE | O_NOFOLLOW, S_IRUSR | S_IWUSR);
	if (err == 0) {
		gLogReady = true;
		// Flush backlog BEFORE emitting the readiness SYSLOG to keep earliest timestamps at file top.
		krnldbgFlushToFile(true);
		SYSLOG("krnldbg", "Log file ready: %s", gLogFilePath);
		if (gLogInitTimer) { gLogInitTimer->cancelTimeout(); gLogInitTimer->disable(); }
	} else {
		SYSLOG("krnldbg", "Log file not ready (err=%d) retry in %ums", err, gLogRetryMs);
		// Fallback after persistent EPERM/EACCES to /private/var/tmp
		if ((err == EPERM || err == EACCES) && strcmp(gLogFilePath, "/private/var/tmp/krnl.log") != 0) {
			static uint32_t attempts = 0; attempts++;
			if (attempts >= 3) {
				strlcpy(gLogFilePath, "/private/var/tmp/krnl.log", sizeof(gLogFilePath));
				SYSLOG("krnldbg", "Switching log path fallback to %s due to repeated permission errors", gLogFilePath);
				attempts = 0;
			}
		}
		if (gLogInitTimer) { gLogInitTimer->setTimeoutMS(gLogRetryMs); if (gLogRetryMs < 30000) gLogRetryMs <<= 1; }
	}
	gInFileInit = false;
}

static bool krnldbgShouldAttemptInit() {
	clock_sec_t secs; clock_usec_t usecs; clock_get_system_microtime(&secs, &usecs);
	return secs >= gLogInitUptimeSecMin;
}

static const char *krnldbgBasename(const char *path) {
	if (!path || !path[0]) return path;
	const char *slash = strrchr(path, '/');
	return slash ? (slash + 1) : path;
}

static bool krnldbgIsDigit(char c) {
	return c >= '0' && c <= '9';
}

static const char *krnldbgNormalizeBsdName(const char *name) {
	if (!name) return name;
	const char *prefix = "/dev/";
	if (strncmp(name, prefix, 5) == 0) return name + 5;
	return name;
}

static bool krnldbgMatchVolumeBase(const char *base, const char *target) {
	if (!base || !target || !target[0]) return false;
	if (strcmp(base, target) == 0) return true;

	size_t targetLen = strlen(target);
	if (strncmp(base, target, targetLen) != 0) return false;
	const char *suffix = base + targetLen;
	if (suffix[0] == '\0') return true;

	// Accept "USB 1" etc. (macOS renames on conflict with a stale placeholder)
	if (gStalePlaceholderDetected && suffix[0] == ' ' && krnldbgIsDigit(suffix[1])) {
		const char *p = suffix + 1;
		while (*p) {
			if (!krnldbgIsDigit(*p)) break;
			p++;
		}
		if (*p == '\0') {
			SYSLOG("krnldbg", "Accepting numbered variant '%s' for target '%s' (stale placeholder exists)", base, target);
			return true;
		}
	}

	// Allow APFS data volume suffix: "name - Data"
	if (strncmp(suffix, " - Data", 7) == 0) {
		suffix += 7;
		if (suffix[0] == '\0') return true;
		if (suffix[0] == ' ' && krnldbgIsDigit(suffix[1])) {
			suffix++;
			while (*suffix) {
				if (!krnldbgIsDigit(*suffix)) return false;
				suffix++;
			}
			return true;
		}
	}

	return false;
}

static bool krnldbgParseVolumePath(const char *path, char *outVol, size_t outVolSize, char *outRel, size_t outRelSize) {
	const char *prefix = "/Volumes/";
	if (!path || strncmp(path, prefix, strlen(prefix)) != 0) return false;
	const char *start = path + strlen(prefix);
	const char *slash = strchr(start, '/');
	if (!slash) {
		strlcpy(outVol, start, outVolSize);
		strlcpy(outRel, gTargetRelPath, outRelSize);
		return outVol[0] != '\0' && outRel[0] == '/';
	}
	if (slash == start) return false;

	size_t volLen = (size_t)(slash - start);
	if (volLen >= outVolSize) volLen = outVolSize - 1;
	memcpy(outVol, start, volLen);
	outVol[volLen] = '\0';

	if (slash[1] == '\0') { // trailing slash: default file name
		strlcpy(outRel, gTargetRelPath, outRelSize);
	} else {
		strlcpy(outRel, slash, outRelSize);
		if (outRel[0] != '/') {
			char tmp[160];
			snprintf(tmp, sizeof(tmp), "/%s", outRel);
			strlcpy(outRel, tmp, outRelSize);
		}
	}

	return outVol[0] != '\0' && outRel[0] == '/';
}

struct KdbgVolumeSearchCtx {
	const char *targetName;
	const char *targetBsd;
	const char *relPath;
	char *outPath;
	size_t outPathSize;
	bool found;
	vfs_context_t ctxt;
};

static int krnldbgVolumeIterate(mount_t mp, void *arg) {
	KdbgVolumeSearchCtx *ctx = reinterpret_cast<KdbgVolumeSearchCtx *>(arg);
	if (!ctx || !ctx->relPath) return VFS_RETURNED;
	uint64_t mntflags = vfs_flags(mp);
	// Refreshing a hung network mount can block the work loop for minutes
	if (ctx->ctxt && (mntflags & MNT_LOCAL)) vfs_update_vfsstat(mp, ctx->ctxt, VFS_KERNEL_EVENT);
	struct vfsstatfs *st = vfs_statfs(mp);
	if (!st) return VFS_RETURNED;
	const char *mnt = st->f_mntonname;
	if (!mnt[0]) return VFS_RETURNED;

	char fstype[16] = {0};
	vfs_name(mp, fstype);

	const char *base = krnldbgBasename(mnt);
	DBGLOG("krnldbg", "VFS iter: '%s' (%s) flags=0x%llx blocks=%llu",
	       mnt, fstype, mntflags, (unsigned long long)st->f_blocks);

	if (mntflags & MNT_RDONLY) {
		DBGLOG("krnldbg", "  -> skipped: read-only");
		return VFS_RETURNED;
	}

	// Reject autofs trigger mounts (transient placeholders before real mount)
	if (strcmp(fstype, "autofs") == 0) {
		DBGLOG("krnldbg", "  -> skipped: autofs");
		return VFS_RETURNED;
	}

	// Require actual backing storage (autofs/placeholders report zero blocks)
	if (st->f_blocks == 0 || st->f_bsize == 0) {
		DBGLOG("krnldbg", "  -> skipped: no storage");
		return VFS_RETURNED;
	}

	if (ctx->targetBsd && ctx->targetBsd[0]) {
		const char *from = st->f_mntfromname;
		if (!from || !from[0]) return VFS_RETURNED;
		const char *fromBase = krnldbgBasename(from);
		const char *target = krnldbgNormalizeBsdName(ctx->targetBsd);
		if (strcmp(fromBase, target) != 0) {
			DBGLOG("krnldbg", "  -> skipped: BSD mismatch '%s' != '%s'", fromBase, target);
			return VFS_RETURNED;
		}
	} else {
		if (!ctx->targetName || !ctx->targetName[0]) return VFS_RETURNED;
		if (!krnldbgMatchVolumeBase(base, ctx->targetName)) {
			DBGLOG("krnldbg", "  -> skipped: name mismatch '%s' != '%s'", base, ctx->targetName);
			return VFS_RETURNED;
		}
	}

	if (strlen(mnt) + strlen(ctx->relPath) >= ctx->outPathSize) {
		SYSLOG("krnldbg", "Volume match %s skipped: log path longer than %zu bytes", mnt, ctx->outPathSize - 1);
		return VFS_RETURNED;
	}
	SYSLOG("krnldbg", "Volume match found: %s", mnt);
	strlcpy(ctx->outPath, mnt, ctx->outPathSize);
	strlcat(ctx->outPath, ctx->relPath, ctx->outPathSize);
	ctx->found = true;
	return VFS_RETURNED_DONE;
}

// True if /Volumes/<name> is a plain directory, not a mount (stale placeholder)
static bool krnldbgIsStaleVolumeDir(const char *volName) {
	if (!volName || !volName[0]) return false;

	char path[256];
	snprintf(path, sizeof(path), "/Volumes/%s", volName);

	vfs_context_t ctx = vfs_context_create(nullptr);
	if (!ctx) return false;

	vnode_t vp = NULLVP;
	errno_t err = vnode_lookup(path, 0, &vp, ctx);
	if (err || !vp) {
		vfs_context_rele(ctx);
		return false; // Path doesn't exist
	}

	// Check if this is a directory
	if (!vnode_isdir(vp)) {
		vnode_put(vp);
		vfs_context_rele(ctx);
		return false;
	}

	// Check if anything is mounted here by comparing mount points
	// If the directory's mount is the same as /Volumes, it's not a separate mount
	mount_t volMnt = vnode_mount(vp);
	vnode_put(vp);

	// Look up /Volumes to compare
	vnode_t volumesVp = NULLVP;
	err = vnode_lookup("/Volumes", 0, &volumesVp, ctx);
	if (err || !volumesVp) {
		vfs_context_rele(ctx);
		return false;
	}

	mount_t volumesMnt = vnode_mount(volumesVp);
	vnode_put(volumesVp);
	vfs_context_rele(ctx);

	// If they're on the same mount, /Volumes/USB is just a placeholder directory
	bool isStale = (volMnt == volumesMnt);
	if (isStale) {
		SYSLOG("krnldbg", "Detected stale placeholder directory: %s", path);
	}
	return isStale;
}

static void krnldbgSearchVolume() {
	if (!gVolumeSearchActive || (gTargetVolumeName[0] == '\0' && gTargetBSDName[0] == '\0')) return;
	if (gLogReady) return; // already found

	uint32_t attempt = __c11_atomic_fetch_add(&gVolumeSearchAttempts, 1, __ATOMIC_RELAXED);

	// Early on, look for a stale placeholder that would make macOS rename the volume
	if (attempt <= 3 && gTargetVolumeName[0] && !gStalePlaceholderDetected) {
		gStalePlaceholderDetected = krnldbgIsStaleVolumeDir(gTargetVolumeName);
	}
	if ((attempt % 10) == 1) { // periodic progress
		if (gTargetBSDName[0]) {
			SYSLOG("krnldbg", "Mount search attempt %u for BSD '%s'", attempt, gTargetBSDName);
		} else {
			SYSLOG("krnldbg", "Volume search attempt %u for '%s'", attempt, gTargetVolumeName);
		}
	}
	
	KdbgVolumeSearchCtx ctx = {};
	ctx.targetName = gTargetVolumeName;
	ctx.targetBsd = gTargetBSDName;
	ctx.relPath = gTargetRelPath[0] ? gTargetRelPath : "/krnl.log";
	ctx.outPath = gLogFilePath;
	ctx.outPathSize = sizeof(gLogFilePath);
	ctx.found = false;
	ctx.ctxt = vfs_context_create(nullptr);
	if (vfs_iterate(0, krnldbgVolumeIterate, &ctx) == 0 && ctx.found) {
		SYSLOG("krnldbg", "Found target mount at %s", gLogFilePath);
		gVolumeSearchActive = false;
		krnldbgUpdateIORegDumpPath();
		SYSLOG("krnldbg", "IORegistry dump path updated: %s", gIORegDumpPath);
		if (ctx.ctxt) vfs_context_rele(ctx.ctxt);
		return;
	}
	if (ctx.ctxt) vfs_context_rele(ctx.ctxt);

	// Fallback decision: if too many attempts, abandon volume search and use tmp path
	if (attempt >= gMaxVolumeSearchAttemptsBeforeFallback) {
		if (gTargetBSDName[0]) {
			SYSLOG("krnldbg", "BSD '%s' not found after %u attempts, falling back to /private/var/tmp", gTargetBSDName, attempt);
		} else {
			SYSLOG("krnldbg", "Volume '%s' not found after %u attempts, falling back to /private/var/tmp", gTargetVolumeName, attempt);
		}
		strlcpy(gLogFilePath, "/private/var/tmp/krnl.log", sizeof(gLogFilePath));
		gForcedTmpPath = true;
		gVolumeSearchActive = false; // stop searching
	}
}

static void krnldbgFlushTimer(OSObject *, IOTimerEventSource *) {
	// Force flush each interval to keep file roughly time-ordered and avoid large backlog.
	krnldbgFlushToFile(true);
	if (gLogTimer) gLogTimer->setTimeoutMS(gFlushIntervalMs);
}

static void hookedConsoleWrite(const char *buf, int len) {
	if (!origConsoleWrite) return;
	if (gConsoleCapture && buf && len > 0 && gLogBuffer) {
		boolean_t intr = ml_set_interrupts_enabled(FALSE);
		KrnldbgLineAccum *a = krnldbgCurrentConsoleAccum();
		if (a && !a->busy) {
			a->busy = true;
			krnldbgAccumBytes(a, buf, (uint32_t)len);
			a->busy = false;
		} else {
			__c11_atomic_fetch_add(&gLogDropped, (uint64_t)len, __ATOMIC_RELAXED);
		}
		ml_set_interrupts_enabled(intr);
		// File I/O can block, so wake the flush timer instead of flushing here
		if (gOpportunisticFlush && intr && gLogTimer && gLogReady &&
		    __c11_atomic_load(&gLogWritePos, __ATOMIC_RELAXED) -
		    __c11_atomic_load(&gFlushedPos, __ATOMIC_RELAXED) >= gFlushThreshold)
			gLogTimer->setTimeoutMS(0);
	}
	origConsoleWrite(buf, len);
}

// IORegistry dump: pretty-print helpers (ioreg -l style)

// Bounded append; outPos never passes outMax - 1
static void krnldbgAppendf(char *outBuf, size_t *outPos, size_t outMax, const char *fmt, ...) __printflike(4, 5);
static void krnldbgAppendf(char *outBuf, size_t *outPos, size_t outMax, const char *fmt, ...) {
	if (*outPos + 1 >= outMax) return;
	va_list ap;
	va_start(ap, fmt);
	int w = vsnprintf(outBuf + *outPos, outMax - *outPos, fmt, ap);
	va_end(ap);
	if (w <= 0) return;
	size_t room = outMax - *outPos - 1;
	*outPos += (size_t)w < room ? (size_t)w : room;
}

static void krnldbgWriteTreePrefix(int depth, char *outBuf, size_t *outPos, size_t outMax, bool withBar = true) {
	for (int i = 0; i < depth && *outPos < outMax - 4; i++) {
		outBuf[(*outPos)++] = ' ';
		outBuf[(*outPos)++] = ' ';
		if (withBar && i < depth - 1) {
			outBuf[(*outPos)++] = '|';
			outBuf[(*outPos)++] = ' ';
		}
	}
}

static void krnldbgFormatValue(OSObject *obj, char *outBuf, size_t *outPos, size_t outMax, int depth, bool compact);

static void krnldbgFormatData(OSData *data, char *outBuf, size_t *outPos, size_t outMax) {
	if (!data || *outPos >= outMax - 16) return;

	unsigned int len = data->getLength();
	const uint8_t *bytes = (const uint8_t *)data->getBytesNoCopy();

	outBuf[(*outPos)++] = '<';

	unsigned int showLen = len;
	bool truncated = false;
	if (showLen > 64 && !gSkipDataTruncation) {
		showLen = 64;
		truncated = true;
	}

	for (unsigned int i = 0; i < showLen && *outPos < outMax - 8; i++) {
		if (i > 0 && (i % 4) == 0) outBuf[(*outPos)++] = ' ';
		krnldbgAppendf(outBuf, outPos, outMax, "%02x", bytes[i]);
	}

	if (truncated && *outPos < outMax - 32)
		krnldbgAppendf(outBuf, outPos, outMax, "...%u total bytes", len);

	if (*outPos < outMax) outBuf[(*outPos)++] = '>';
}

static void krnldbgFormatDict(OSDictionary *dict, char *outBuf, size_t *outPos, size_t outMax, int depth, bool compact) {
	if (!dict || *outPos >= outMax - 8) return;

	outBuf[(*outPos)++] = '{';

	OSIterator *iter = OSCollectionIterator::withCollection(dict);
	if (iter) {
		bool first = true;
		OSSymbol *key;
		while ((key = OSDynamicCast(OSSymbol, iter->getNextObject()))) {
			OSObject *val = dict->getObject(key);
			if (!val) continue;

			if (!first) {
				outBuf[(*outPos)++] = ',';
			}
			first = false;

			krnldbgAppendf(outBuf, outPos, outMax, "\"%s\"=", key->getCStringNoCopy());

			krnldbgFormatValue(val, outBuf, outPos, outMax, depth + 1, true);

			if (*outPos >= outMax - 16) break;
		}
		iter->release();
	}

	if (*outPos < outMax) outBuf[(*outPos)++] = '}';
}

static void krnldbgFormatArray(OSArray *arr, char *outBuf, size_t *outPos, size_t outMax, int depth) {
	if (!arr || *outPos >= outMax - 8) return;

	outBuf[(*outPos)++] = '(';

	unsigned int count = arr->getCount();
	for (unsigned int i = 0; i < count && *outPos < outMax - 16; i++) {
		if (i > 0) outBuf[(*outPos)++] = ',';
		OSObject *obj = arr->getObject(i);
		if (obj) {
			krnldbgFormatValue(obj, outBuf, outPos, outMax, depth + 1, true);
		}
	}

	if (*outPos < outMax) outBuf[(*outPos)++] = ')';
}

static void krnldbgFormatValue(OSObject *obj, char *outBuf, size_t *outPos, size_t outMax, int depth, bool compact) {
	if (!obj || *outPos >= outMax - 32) return;

	if (OSString *str = OSDynamicCast(OSString, obj)) {
		const char *cstr = str->getCStringNoCopy();
		if (cstr) krnldbgAppendf(outBuf, outPos, outMax, "\"%s\"", cstr);
		return;
	}

	if (OSNumber *num = OSDynamicCast(OSNumber, obj)) {
		unsigned long long val = num->unsigned64BitValue();
		// Small numbers as decimal, large as hex
		krnldbgAppendf(outBuf, outPos, outMax, val <= 9999999 ? "%llu" : "0x%llx", val);
		return;
	}

	if (OSBoolean *b = OSDynamicCast(OSBoolean, obj)) {
		krnldbgAppendf(outBuf, outPos, outMax, "%s", b->isTrue() ? "Yes" : "No");
		return;
	}

	if (OSData *data = OSDynamicCast(OSData, obj)) {
		krnldbgFormatData(data, outBuf, outPos, outMax);
		return;
	}

	if (OSDictionary *dict = OSDynamicCast(OSDictionary, obj)) {
		krnldbgFormatDict(dict, outBuf, outPos, outMax, depth, compact);
		return;
	}

	if (OSArray *arr = OSDynamicCast(OSArray, obj)) {
		krnldbgFormatArray(arr, outBuf, outPos, outMax, depth);
		return;
	}

	if (OSSymbol *sym = OSDynamicCast(OSSymbol, obj)) {
		const char *cstr = sym->getCStringNoCopy();
		if (cstr) krnldbgAppendf(outBuf, outPos, outMax, "\"%s\"", cstr);
		return;
	}

	const OSMetaClass *mc = obj->getMetaClass();
	krnldbgAppendf(outBuf, outPos, outMax, "<%s>", mc ? mc->getClassName() : "?");
}

// IORegistry dump: recursively dump registry tree (ioreg -l style)
static void krnldbgDumpIORegistryEntry(IORegistryEntry *entry,
                                        const IORegistryPlane *plane,
                                        int depth,
                                        char *outBuf,
                                        size_t *outPos,
                                        size_t outMax) {
	if (!entry || *outPos >= outMax - 2048) return;

	krnldbgWriteTreePrefix(depth, outBuf, outPos, outMax, false);

	const char *name = entry->getName(plane);
	if (!name) name = "(unnamed)";
	const char *className = entry->getMetaClass() ? entry->getMetaClass()->getClassName() : "?";

	uint64_t entryID = entry->getRegistryEntryID();

	// Write entry header: +-o Name  <class ClassName, id 0xXXX, retain N>
	krnldbgAppendf(outBuf, outPos, outMax, "+-o %s  <class %s, id 0x%llx, retain %d>\n",
	               name, className, entryID, entry->getRetainCount());

	OSDictionary *props = entry->dictionaryWithProperties();
	if (props && props->getCount() > 0) {
		krnldbgWriteTreePrefix(depth + 1, outBuf, outPos, outMax, true);
		krnldbgAppendf(outBuf, outPos, outMax, "| {\n");

		OSIterator *iter = OSCollectionIterator::withCollection(props);
		if (iter) {
			OSSymbol *key;
			while ((key = OSDynamicCast(OSSymbol, iter->getNextObject()))) {
				OSObject *val = props->getObject(key);
				if (!val) continue;

				krnldbgWriteTreePrefix(depth + 1, outBuf, outPos, outMax, true);
				krnldbgAppendf(outBuf, outPos, outMax, "|   \"%s\" = ", key->getCStringNoCopy());

				krnldbgFormatValue(val, outBuf, outPos, outMax, depth + 2, false);

				if (*outPos < outMax) outBuf[(*outPos)++] = '\n';

				if (*outPos >= outMax - 256) break;
			}
			iter->release();
		}

		krnldbgWriteTreePrefix(depth + 1, outBuf, outPos, outMax, true);
		krnldbgAppendf(outBuf, outPos, outMax, "| }\n");

		props->release();
	} else if (props) {
		props->release();
	}

	OSIterator *childIter = entry->getChildIterator(plane);
	if (childIter) {
		IORegistryEntry *child;
		while ((child = OSDynamicCast(IORegistryEntry, childIter->getNextObject()))) {
			krnldbgDumpIORegistryEntry(child, plane, depth + 1, outBuf, outPos, outMax);
		}
		childIter->release();
	}
}

static void krnldbgTriggerIORegDump() {
	if (__c11_atomic_load(&gSystemShuttingDown, __ATOMIC_ACQUIRE)) {
		SYSLOG("krnldbg", "IORegistry dump skipped: system shutting down");
		return;
	}

	if (__c11_atomic_exchange(&gDumpInProgress, 1, __ATOMIC_ACQUIRE)) {
		SYSLOG("krnldbg", "IORegistry dump already in progress, skipping");
		return;
	}

	// Allocate large buffer (IORegistry can be 20-50MB without truncation)
	const size_t kDumpBufSize = 64 * 1024 * 1024;  // 64MB
	char *dumpBuf = (char *)IOMalloc(kDumpBufSize);
	if (!dumpBuf) {
		SYSLOG("krnldbg", "Failed to allocate IORegistry dump buffer");
		__c11_atomic_store(&gDumpInProgress, 0, __ATOMIC_RELEASE);
		return;
	}

	size_t dumpPos = 0;

	clock_sec_t secs; clock_usec_t usecs;
	clock_get_system_microtime(&secs, &usecs);
	int hdr = snprintf(dumpBuf, kDumpBufSize,
	                   "IORegistry Dump at %llu.%06u\n"
	                   "======================================\n\n",
	                   (unsigned long long)secs, (unsigned)usecs);
	if (hdr > 0) dumpPos = hdr;

	IORegistryEntry *root = IORegistryEntry::getRegistryRoot();
	if (root) {
		krnldbgDumpIORegistryEntry(root, gIOServicePlane, 0, dumpBuf, &dumpPos, kDumpBufSize);
	} else {
		SYSLOG("krnldbg", "Failed to get IORegistry root");
	}

	// Write to file (but avoid /Volumes paths if volume not ready - would create phantom mounts)
	if (dumpPos > 0 && gIORegDumpPath[0]) {
		bool canWrite = true;
		if (strncmp(gIORegDumpPath, "/Volumes/", 9) == 0 && !gLogReady) {
			SYSLOG("krnldbg", "IORegistry dump skipped: volume not ready yet");
			canWrite = false;
		}
		if (canWrite) {
			int err = krnldbgWriteFile(gIORegDumpPath, dumpBuf, dumpPos, false);
			if (err == 0) {
				SYSLOG("krnldbg", "IORegistry dumped to %s (%zu bytes)", gIORegDumpPath, dumpPos);
			} else {
				SYSLOG("krnldbg", "Failed to write IORegistry dump (err=%d)", err);
			}
		}
	}

	IOFree(dumpBuf, kDumpBufSize);
	__c11_atomic_store(&gDumpInProgress, 0, __ATOMIC_RELEASE);
}

// Dump loaded kexts (similar to kextstat | grep -v com.apple)
static void krnldbgTriggerKextDump() {
	if (__c11_atomic_load(&gSystemShuttingDown, __ATOMIC_ACQUIRE)) {
		SYSLOG("krnldbg", "Kext dump skipped: system shutting down");
		return;
	}

	if (__c11_atomic_exchange(&gKextDumpInProgress, 1, __ATOMIC_ACQUIRE)) {
		SYSLOG("krnldbg", "Kext dump already in progress, skipping");
		return;
	}

	const size_t kBufSize = 256 * 1024;  // 256KB should be plenty
	char *dumpBuf = (char *)IOMalloc(kBufSize);
	if (!dumpBuf) {
		SYSLOG("krnldbg", "Failed to allocate kext dump buffer");
		__c11_atomic_store(&gKextDumpInProgress, 0, __ATOMIC_RELEASE);
		return;
	}

	size_t dumpPos = 0;

	clock_sec_t secs; clock_usec_t usecs;
	clock_get_system_microtime(&secs, &usecs);
	int hdr = snprintf(dumpBuf, kBufSize,
	                   "Loaded Kexts (non-Apple) at %llu.%06u\n"
	                   "==========================================\n"
	                   "Index  Refs  Address             Size        Name (Version)\n"
	                   "-----  ----  ------------------  ----------  --------------\n",
	                   (unsigned long long)secs, (unsigned)usecs);
	if (hdr > 0) dumpPos = hdr;

	// gcopyLoadedKextInfo returns a dictionary keyed by bundle ID (resolved at runtime)
	OSDictionary *kextInfo = nullptr;
	if (gcopyLoadedKextInfo) {
		kextInfo = gcopyLoadedKextInfo(nullptr, nullptr);
	}

	if (kextInfo) {
		OSCollectionIterator *iter = OSCollectionIterator::withCollection(kextInfo);
		if (iter) {
			int index = 0;
			OSString *bundleID;
			while ((bundleID = OSDynamicCast(OSString, iter->getNextObject()))) {
				const char *idStr = bundleID->getCStringNoCopy();
				if (!idStr) continue;

				if (strncmp(idStr, "com.apple.", 10) == 0) continue;

				OSDictionary *info = OSDynamicCast(OSDictionary, kextInfo->getObject(bundleID));
				if (!info) continue;

				const char *version = "?";
				OSString *verStr = OSDynamicCast(OSString, info->getObject("CFBundleVersion"));
				if (verStr) version = verStr->getCStringNoCopy();

				uint64_t loadAddr = 0;
				OSNumber *addrNum = OSDynamicCast(OSNumber, info->getObject("OSBundleLoadAddress"));
				if (addrNum != nullptr) loadAddr = addrNum->unsigned64BitValue();

				uint64_t loadSize = 0;
				OSNumber *sizeNum = OSDynamicCast(OSNumber, info->getObject("OSBundleLoadSize"));
				if (sizeNum != nullptr) loadSize = sizeNum->unsigned64BitValue();

				uint32_t refs = 0;
				OSNumber *refNum = OSDynamicCast(OSNumber, info->getObject("OSBundleRetainCount"));
				if (refNum != nullptr) refs = refNum->unsigned32BitValue();

				int written = snprintf(dumpBuf + dumpPos, kBufSize - dumpPos,
				                       "%5d  %4u  0x%016llx  %10llu  %s (%s)\n",
				                       index, refs, loadAddr, loadSize, idStr, version);
				if (written > 0 && dumpPos + written < kBufSize) {
					dumpPos += written;
				}
				index++;
			}
			iter->release();
		}
		kextInfo->release();
	} else {
		int written = snprintf(dumpBuf + dumpPos, kBufSize - dumpPos,
		                       "(Failed to get kext info)\n");
		if (written > 0) dumpPos += written;
	}

	int footer = snprintf(dumpBuf + dumpPos, kBufSize - dumpPos,
	                      "\n==========================================\n");
	if (footer > 0 && dumpPos + footer < kBufSize) dumpPos += footer;

	if (dumpPos > 0 && gKextDumpPath[0]) {
		bool canWrite = true;
		if (strncmp(gKextDumpPath, "/Volumes/", 9) == 0 && !gLogReady) {
			SYSLOG("krnldbg", "Kext dump skipped: volume not ready yet");
			canWrite = false;
		}
		if (canWrite) {
			int err = krnldbgWriteFile(gKextDumpPath, dumpBuf, dumpPos, false);
			if (err == 0) {
				SYSLOG("krnldbg", "Kext list dumped to %s (%zu bytes)", gKextDumpPath, dumpPos);
			} else {
				SYSLOG("krnldbg", "Failed to write kext dump (err=%d)", err);
			}
		}
	}

	IOFree(dumpBuf, kBufSize);
	__c11_atomic_store(&gKextDumpInProgress, 0, __ATOMIC_RELEASE);
}

// Fallback when there is no work loop: keep slow dumps off the HID event thread
static void krnldbgRunAsync(thread_call_t *call, void (*fn)()) {
	if (!*call)
		*call = thread_call_allocate([](thread_call_param_t p0, thread_call_param_t) {
			reinterpret_cast<void (*)()>(p0)();
		}, reinterpret_cast<thread_call_param_t>(fn));
	if (*call) thread_call_enter(*call);
	else fn();
}

static void krnldbgScheduleKextDump() {
	// Schedule dump on workloop for thread safety
	if (gLogWorkLoop) {
		IOTimerEventSource *dumpTimer = IOTimerEventSource::timerEventSource(
			gLogWorkLoop,
			[](OSObject *, IOTimerEventSource *timer) {
				krnldbgTriggerKextDump();
				if (timer) {
					timer->cancelTimeout();
					gLogWorkLoop->removeEventSource(timer);
					timer->release();
				}
			}
		);
		if (dumpTimer && gLogWorkLoop->addEventSource(dumpTimer) == kIOReturnSuccess) {
			dumpTimer->setTimeoutMS(1);
			dumpTimer->enable();
			return;
		}
		if (dumpTimer) dumpTimer->release();
	}
	static thread_call_t call = nullptr;
	krnldbgRunAsync(&call, krnldbgTriggerKextDump);
}

static void krnldbgScheduleIORegDump() {
	// Schedule dump on workloop for thread safety (avoid interrupt context)
	if (gLogWorkLoop) {
		IOTimerEventSource *dumpTimer = IOTimerEventSource::timerEventSource(
			gLogWorkLoop,
			[](OSObject *, IOTimerEventSource *timer) {
				krnldbgTriggerIORegDump();
				if (timer) {
					timer->cancelTimeout();
					gLogWorkLoop->removeEventSource(timer);
					timer->release();
				}
			}
		);
		if (dumpTimer && gLogWorkLoop->addEventSource(dumpTimer) == kIOReturnSuccess) {
			dumpTimer->setTimeoutMS(1);  // Execute ASAP
			dumpTimer->enable();
			return;
		}
		if (dumpTimer) dumpTimer->release();
	}
	static thread_call_t call = nullptr;
	krnldbgRunAsync(&call, krnldbgTriggerIORegDump);
}

// Hotkey detection shared by both dispatchKeyboardEvent variants
static void krnldbgHandleKey(unsigned usagePage, unsigned usage, unsigned value, unsigned options) {
	if (usagePage == 0x07) {
		if (gHIDKeyLogEnabled) {
			DBGLOG("krnldbg", "HID Key: usage=0x%x value=%u options=0x%x", usage, value, options);
		}

		if (usage == kHIDUsage_KeyboardLeftControl || usage == kHIDUsage_KeyboardRightControl) {
			if (value) __c11_atomic_fetch_or(&gModifierState, kModCtrl, __ATOMIC_RELAXED);
			else __c11_atomic_fetch_and(&gModifierState, ~kModCtrl, __ATOMIC_RELAXED);
		}
		if (usage == kHIDUsage_KeyboardLeftShift || usage == kHIDUsage_KeyboardRightShift) {
			if (value) __c11_atomic_fetch_or(&gModifierState, kModShift, __ATOMIC_RELAXED);
			else __c11_atomic_fetch_and(&gModifierState, ~kModShift, __ATOMIC_RELAXED);
		}

		if (gHotkeyEnabled && value == 1 && usage == kHIDUsage_KeyboardD) {
			unsigned mods = __c11_atomic_load(&gModifierState, __ATOMIC_RELAXED);
			if ((mods & (kModCtrl | kModShift)) == (kModCtrl | kModShift)) {
				uint64_t now = mach_absolute_time();
				uint64_t last = __c11_atomic_load(&gLastDumpTime, __ATOMIC_RELAXED);

				if (now - last > kDumpDebounceNs) {
					if (__c11_atomic_compare_exchange_strong(&gLastDumpTime, &last, now,
					                                          __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
						SYSLOG("krnldbg", "Hotkey Ctrl+Shift+D detected, triggering IORegistry dump");
						krnldbgScheduleIORegDump();
					}
				}
			}
		}

		if (gHotkeyEnabled && value == 1 && usage == kHIDUsage_KeyboardK) {
			unsigned mods = __c11_atomic_load(&gModifierState, __ATOMIC_RELAXED);
			if ((mods & (kModCtrl | kModShift)) == (kModCtrl | kModShift)) {
				uint64_t now = mach_absolute_time();
				uint64_t last = __c11_atomic_load(&gLastKextDumpTime, __ATOMIC_RELAXED);

				if (now - last > kDumpDebounceNs) {
					if (__c11_atomic_compare_exchange_strong(&gLastKextDumpTime, &last, now,
					                                          __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
						SYSLOG("krnldbg", "Hotkey Ctrl+Shift+K detected, triggering kext list dump");
						krnldbgScheduleKextDump();
					}
				}
			}
		}
	}
}

static void hookedDispatchKeyboardEvent(IOHIDEventService *self, unsigned long long timestamp,
                                         unsigned usagePage, unsigned usage, unsigned value, unsigned options) {
	krnldbgHandleKey(usagePage, usage, value, options);
	if (origDispatchKeyboardEvent)
		origDispatchKeyboardEvent(self, timestamp, usagePage, usage, value, options);
}

static void hookedDispatchKeyboardEvent7(IOHIDEventService *self, unsigned long long timestamp,
                                          unsigned usagePage, unsigned usage, unsigned value,
                                          uint8_t a, uint8_t b, unsigned options) {
	krnldbgHandleKey(usagePage, usage, value, options);
	if (origDispatchKeyboardEvent7)
		origDispatchKeyboardEvent7(self, timestamp, usagePage, usage, value, a, b, options);
}

static void routeLogs(KernelPatcher &patcher) {
	KernelPatcher::RouteRequest reqs[] {
		KernelPatcher::RouteRequest("_console_write", hookedConsoleWrite, reinterpret_cast<mach_vm_address_t &>(origConsoleWrite))
	};

	if (!patcher.routeMultiple(KernelPatcher::KernelID, reqs, arrsize(reqs))) {
		SYSLOG("krnldbg", "Failed to route one or more log symbols");
	} else {
		SYSLOG("krnldbg", "Hooked all necessary log symbols");
	}

	// msgbuf capture (ring not allocated yet, so the backfill leaves no gap or duplicates)
	if (!checkKernelArgument("-krnldbgnomsgbuf")) {
		mach_vm_address_t mbAddr = patcher.solveSymbol(KernelPatcher::KernelID, "_msgbufp");
		KrnldbgMsgBuf *mb = mbAddr ? *reinterpret_cast<KrnldbgMsgBuf **>(mbAddr) : nullptr;
		if (mb && mb->msg_magic == kMsgBufMagic && mb->msg_size > 0 && mb->msg_bufc) {
			gMsgBufPP = reinterpret_cast<KrnldbgMsgBuf **>(mbAddr);
			gMsgBufActive = true;
			// console mirrors msgbuf; capturing both duplicates lines
			gConsoleCapture = checkKernelArgument("-krnldbgconsolelog");
			PE_parse_boot_argn("krnldbgmsgint", &gMsgPollMs, sizeof(gMsgPollMs));
			if (gMsgPollMs < kMsgPollMinMs) gMsgPollMs = kMsgPollMinMs;
			gMsgPollCurMs = gMsgPollMs;
			SYSLOG("krnldbg", "msgbuf capture enabled: size=%d poll=%ums console capture=%d",
			       mb->msg_size, gMsgPollMs, gConsoleCapture);
		} else {
			SYSLOG("krnldbg", "msgbuf unavailable (addr=%d magic ok=%d), using console_write capture only",
			       mbAddr != 0, mb && mb->msg_magic == kMsgBufMagic);
		}
	} else {
		SYSLOG("krnldbg", "msgbuf capture disabled by boot arg, using console_write capture only");
	}

	// First-panic tail echo (echo only, then tail-calls the original)
	KernelPatcher::RouteRequest ptReq("_panic_trap_to_debugger", hookedPanicTrapToDebugger, reinterpret_cast<mach_vm_address_t &>(origPanicTrap));
	if (!patcher.routeMultiple(KernelPatcher::KernelID, &ptReq, 1)) {
		SYSLOG("krnldbg", "Failed to hook _panic_trap_to_debugger, no first-panic tail echo");
		patcher.clearError();
	} else {
		SYSLOG("krnldbg", "First-panic hook installed (_panic_trap_to_debugger)");
	}
	// Direct UART output for the first-panic echo, only if serial output is enabled
	uint32_t serialArg = 0;
	if (PE_parse_boot_argn("serial", &serialArg, sizeof(serialArg)) && (serialArg & 1)) {
		static const char *putcSyms[] = {"_pal_serial_putc_nocr", "_pal_serial_putc", "_serial_putc"};
		for (size_t i = 0; i < arrsize(putcSyms) && !gCnputcUnbuffered; i++) {
			gCnputcUnbuffered = reinterpret_cast<cnputcFunc>(patcher.solveSymbol(KernelPatcher::KernelID, putcSyms[i]));
			patcher.clearError();
			if (gCnputcUnbuffered) {
				gDirectPutcNoCr = (i == 0);
				SYSLOG("krnldbg", "First-panic echo via %s", putcSyms[i]);
			}
		}
	}
	if (!gCnputcUnbuffered) SYSLOG("krnldbg", "First-panic echo unavailable (needs serial=1+)");

	// Hook halt_all_cpus to force hardware reset after the kernel's full panic formatting
	if (gPanicHookEnabled) {
		// Primary hook: PEHaltRestart — intercepts BEFORE the firmware/IOKit calls that hang
		KernelPatcher::RouteRequest peReq("_PEHaltRestart", hookedPEHaltRestart, reinterpret_cast<mach_vm_address_t &>(origPEHaltRestart));
		if (!patcher.routeMultiple(KernelPatcher::KernelID, &peReq, 1)) {
			SYSLOG("krnldbg", "Failed to hook _PEHaltRestart");
		} else {
			SYSLOG("krnldbg", "Panic reset hook installed (_PEHaltRestart)");
		}

		// Fallback hook: halt_all_cpus — in case PEHaltRestart is bypassed or not called
		KernelPatcher::RouteRequest haltReq("_halt_all_cpus", hookedHaltAllCpus, reinterpret_cast<mach_vm_address_t &>(origHaltAllCpus));
		if (!patcher.routeMultiple(KernelPatcher::KernelID, &haltReq, 1)) {
			SYSLOG("krnldbg", "Failed to hook _halt_all_cpus");
		} else {
			SYSLOG("krnldbg", "Panic reset hook installed (_halt_all_cpus)");
		}

		mach_vm_address_t addr = patcher.solveSymbol(KernelPatcher::KernelID, "_debug_buf_base");
		if (addr) gDebugBufBase = reinterpret_cast<char **>(addr);
		addr = patcher.solveSymbol(KernelPatcher::KernelID, "_debug_buf_ptr");
		if (addr) gDebugBufPtr = reinterpret_cast<char **>(addr);

		SYSLOG("krnldbg", "Panic hook helpers: debug_buf_base=%d debug_buf_ptr=%d consoleWrite=%d PEHaltRestart=%d",
			   gDebugBufBase != nullptr, gDebugBufPtr != nullptr, origConsoleWrite != nullptr, origPEHaltRestart != nullptr);

		gDebuggerPanicStr = reinterpret_cast<const char **>(patcher.solveSymbol(KernelPatcher::KernelID, "_debugger_panic_str"));
		gKernelDebuggerEntryCount = reinterpret_cast<unsigned int *>(patcher.solveSymbol(KernelPatcher::KernelID, "_kernel_debugger_entry_count"));
		SYSLOG("krnldbg", "Panic state symbols: debugger_panic_str=%d kernel_debugger_entry_count=%d",
		       gDebuggerPanicStr != nullptr, gKernelDebuggerEntryCount != nullptr);

		mach_vm_address_t panicSaveAddr = patcher.solveSymbol(KernelPatcher::KernelID, "_PESavePanicInfo");
		if (panicSaveAddr) {
			gPESavePanicInfo = reinterpret_cast<PESavePanicInfoFunc>(panicSaveAddr);
			SYSLOG("krnldbg", "PESavePanicInfo resolved");
		}

		// gAppleEFINVRAMPanicSaved resolved via onAppleEFINVRAMLoad callback when kext loads
	}

	mach_vm_address_t kextInfoAddr = patcher.solveSymbol(KernelPatcher::KernelID, "__ZN6OSKext18copyLoadedKextInfoEP7OSArrayS1_");
	if (!kextInfoAddr) {
		// Fallback to older symbol name (first symbol should be present on most cases)
		kextInfoAddr = patcher.solveSymbol(KernelPatcher::KernelID, "_OSKextCopyLoadedKextInfo");
	}
	if (kextInfoAddr) {
		gcopyLoadedKextInfo = reinterpret_cast<copyLoadedKextInfoFunc>(kextInfoAddr);
		SYSLOG("krnldbg", "Resolved copyLoadedKextInfo for kextstat dump");
	} else {
		SYSLOG("krnldbg", "Failed to resolve copyLoadedKextInfo, Ctrl+Shift+K disabled");
	}
}

static void onAppleEFINVRAMLoad(void *user, KernelPatcher &patcher, size_t index, mach_vm_address_t address, size_t size) {
	if (index != kAppleEFINVRAMInfo.loadIndex) return; // Lilu calls every handler for each watched kext
	if (gAppleEFINVRAMPanicSaved) return;

	mach_vm_address_t flagAddr = patcher.solveSymbol(index, "__ZL24gAppleEFINVRAMPanicSaved");
	if (flagAddr) {
		gAppleEFINVRAMPanicSaved = reinterpret_cast<uint8_t *>(flagAddr);
		SYSLOG("krnldbg", "gAppleEFINVRAMPanicSaved resolved");
	} else {
		SYSLOG("krnldbg", "Could not resolve gAppleEFINVRAMPanicSaved in AppleEFINVRAM");
	}
}

static void onIOHIDFamilyLoad(void *user, KernelPatcher &patcher, size_t index, mach_vm_address_t address, size_t size) {
	if (index != kIOHIDFamilyInfo.loadIndex) return;
	if (!gHotkeyEnabled) return;

	if (origDispatchKeyboardEvent || origDispatchKeyboardEvent7) return;

	SYSLOG("krnldbg", "IOHIDFamily detected, installing keyboard hook");

	KernelPatcher::RouteRequest req7("__ZN17IOHIDEventService21dispatchKeyboardEventEyjjjhhj",
	                                 hookedDispatchKeyboardEvent7,
	                                 reinterpret_cast<mach_vm_address_t &>(origDispatchKeyboardEvent7));
	if (patcher.routeMultiple(index, &req7, 1)) {
		SYSLOG("krnldbg", "Keyboard hook installed in IOHIDFamily (7-arg)");
		return;
	}
	patcher.clearError();

	KernelPatcher::RouteRequest req5("__ZN17IOHIDEventService21dispatchKeyboardEventEyjjjj",
	                                 hookedDispatchKeyboardEvent,
	                                 reinterpret_cast<mach_vm_address_t &>(origDispatchKeyboardEvent));
	if (patcher.routeMultiple(index, &req5, 1)) {
		SYSLOG("krnldbg", "Keyboard hook installed in IOHIDFamily (5-arg)");
	} else {
		SYSLOG("krnldbg", "Failed to hook keyboard event in IOHIDFamily, hotkeys disabled");
		gHotkeyEnabled = false;
	}
}

static void onPatcherLoad(void *user, KernelPatcher &patcher) {
	// Panic reset hook is experimental; enabled only with this boot argument
	if (checkKernelArgument("-krnldbgpanicreset")) {
		gPanicHookEnabled = true;
		SYSLOG("krnldbg", "Panic reset hook enabled by boot arg");
	}

	routeLogs(patcher);

	if (checkKernelArgument("-krnldbgnohotkey")) {
		gHotkeyEnabled = false;
		kIOHIDFamilyInfo.switchOff();
		SYSLOG("krnldbg", "Hotkey detection disabled by boot arg");
	}

	// Cache HID key logging setting (expensive to check per-event)
	gHIDKeyLogEnabled = checkKernelArgument("-krnldbgkeylog");
	if (gHIDKeyLogEnabled) {
		SYSLOG("krnldbg", "HID key logging enabled (may leak sensitive info, use with caution)");
	}

	// Cache shutdown wait skip setting (checked frequently in flush path)
	gSkipShutdownWait = checkKernelArgument("-krnldbgskipwait");

	gSkipDataTruncation = checkKernelArgument("-krnldbglogfulldata");

	if (checkKernelArgument("-krnldbglogdisable")) gFileLoggingEnabled = false;
	if (checkKernelArgument("-krnldbglogtmp")) {
		strlcpy(gLogFilePath, "/private/var/tmp/krnl.log", sizeof(gLogFilePath));
		gForcedTmpPath = true;
	}
	// Allow global filename override (used by volume and root-path modes)
	PE_parse_boot_argn("krnldbglogname", gLogFileName, sizeof(gLogFileName));
	// Volume-based logging: krnldbglogvol=VolumeName (searches /Volumes/ for the volume)
	if (PE_parse_boot_argn("krnldbglogvol", gTargetVolumeName, sizeof(gTargetVolumeName))) {
		gVolumeSearchActive = true;
		snprintf(gTargetRelPath, sizeof(gTargetRelPath), "/%s", gLogFileName);
		SYSLOG("krnldbg", "Volume logging enabled: searching for volume '%s', file '%s'", gTargetVolumeName, gLogFileName);
		gTargetBSDName[0] = '\0';
	}
	// BSD-based logging: krnldbglogbsd=diskXsY (resolves mount by device)
	if (PE_parse_boot_argn("krnldbglogbsd", gTargetBSDName, sizeof(gTargetBSDName))) {
		gVolumeSearchActive = true;
		snprintf(gTargetRelPath, sizeof(gTargetRelPath), "/%s", gLogFileName);
		SYSLOG("krnldbg", "BSD logging enabled: searching for device '%s', file '%s'", gTargetBSDName, gLogFileName);
	}
	// Early init: start file creation immediately (uptime = 0)
	if (checkKernelArgument("-krnldbgloginitfast")) {
		gLogInitUptimeSecMin = 0;
		SYSLOG("krnldbg", "Early file init enabled (uptime min = 0)");
	}
	if (checkKernelArgument("-krnldbglogopport")) {
		gOpportunisticFlush = true;
		SYSLOG("krnldbg", "Opportunistic flush enabled");
	}
	// Buffer size in MB (overrides -krnldbglogbig)
	uint32_t bufMB = 0;
	if (PE_parse_boot_argn("krnldbglogbufmb", &bufMB, sizeof(bufMB))) {
		if (bufMB >= 1 && bufMB <= 250) {
			gLogBufSize = (size_t)bufMB * 1024ULL * 1024ULL;
			SYSLOG("krnldbg", "Buffer size set to %uMB", bufMB);
		}
	} else if (checkKernelArgument("-krnldbglogbig")) {
		// Large buffer (64MB) if not explicitly overridden later
		gLogBufSize = 64 * 1024 * 1024;
	}
	if (gFileLoggingEnabled) {
		bool logPathProvided = false;
		if (PE_parse_boot_argn("krnldbglogpath", gLogFilePath, sizeof(gLogFilePath))) {
			logPathProvided = true;
			char parsedVol[sizeof(gTargetVolumeName)] = {0};
			char parsedRel[sizeof(gTargetRelPath)] = {0};
			if (krnldbgParseVolumePath(gLogFilePath, parsedVol, sizeof(parsedVol), parsedRel, sizeof(parsedRel))) {
				strlcpy(gTargetVolumeName, parsedVol, sizeof(gTargetVolumeName));
				strlcpy(gTargetRelPath, parsedRel, sizeof(gTargetRelPath));
				gVolumeSearchActive = true;
				SYSLOG("krnldbg", "Volume logging via path: searching for '%s', rel '%s'", gTargetVolumeName, gTargetRelPath);
				gTargetBSDName[0] = '\0';
			} else {
				gVolumeSearchActive = false;
				gTargetVolumeName[0] = '\0';
				gTargetBSDName[0] = '\0';
			}
		}
		// Shorter root path options to avoid long NVRAM strings
		if (!logPathProvided) {
			char relPath[160] = {0};
			char dirPath[160] = {0};
			if (PE_parse_boot_argn("krnldbglogrel", relPath, sizeof(relPath))) {
				logPathProvided = true;
				if (relPath[0] == '\0') {
					strlcpy(gLogFilePath, "/private/var/tmp/krnl.log", sizeof(gLogFilePath));
				} else if (relPath[0] == '/') {
					strlcpy(gLogFilePath, relPath, sizeof(gLogFilePath));
				} else {
					snprintf(gLogFilePath, sizeof(gLogFilePath), "/%s", relPath);
				}
				size_t len = strlen(gLogFilePath);
				if (len > 0 && gLogFilePath[len - 1] == '/') {
					strlcat(gLogFilePath, gLogFileName, sizeof(gLogFilePath));
				}
			} else if (PE_parse_boot_argn("krnldbglogdir", dirPath, sizeof(dirPath))) {
				logPathProvided = true;
				if (dirPath[0] == '/') {
					strlcpy(gLogFilePath, dirPath, sizeof(gLogFilePath));
				} else {
					snprintf(gLogFilePath, sizeof(gLogFilePath), "/%s", dirPath);
				}
				size_t len = strlen(gLogFilePath);
				if (len == 0 || gLogFilePath[len - 1] != '/') {
					strlcat(gLogFilePath, "/", sizeof(gLogFilePath));
				}
				strlcat(gLogFilePath, gLogFileName, sizeof(gLogFilePath));
			}
			if (logPathProvided) {
				char parsedVol[sizeof(gTargetVolumeName)] = {0};
				char parsedRel[sizeof(gTargetRelPath)] = {0};
				if (krnldbgParseVolumePath(gLogFilePath, parsedVol, sizeof(parsedVol), parsedRel, sizeof(parsedRel))) {
					strlcpy(gTargetVolumeName, parsedVol, sizeof(gTargetVolumeName));
					strlcpy(gTargetRelPath, parsedRel, sizeof(gTargetRelPath));
					gVolumeSearchActive = true;
					SYSLOG("krnldbg", "Volume logging via short path: searching for '%s', rel '%s'", gTargetVolumeName, gTargetRelPath);
					gTargetBSDName[0] = '\0';
				}
			}
		}
		PE_parse_boot_argn("krnldbglogint", &gFlushIntervalMs, sizeof(gFlushIntervalMs));
		if (gFlushIntervalMs < 10) gFlushIntervalMs = 10;
		PE_parse_boot_argn("krnldbglogthresh", &gFlushThreshold, sizeof(gFlushThreshold));
		uint32_t bufKB = 0;
		if (PE_parse_boot_argn("krnldbglogbuf", &bufKB, sizeof(bufKB))) {
			if (bufKB >= 64) {
				if (bufKB > 256000) bufKB = 256000;
				gLogBufSize = (size_t)bufKB * 1024ULL;
			}
		}
	}
	if (!gForcedTmpPath && !strncmp(gLogFilePath, "/var/", 5)) {
		char remap[sizeof(gLogFilePath)];
		snprintf(remap, sizeof(remap), "/private%s", gLogFilePath);
		strlcpy(gLogFilePath, remap, sizeof(gLogFilePath));
		SYSLOG("krnldbg", "Remapped log path to %s", gLogFilePath);
	}
	if (gHotkeyEnabled && gLogFilePath[0]) {
		krnldbgUpdateIORegDumpPath();
		SYSLOG("krnldbg", "IORegistry dump path: %s", gIORegDumpPath);
	}
	// Allocate log buffer now (after potential resize)
	if (gLogBufSize < kLogBufMin) gLogBufSize = kLogBufMin;
	if (gLogBufSize > kLogBufMax) gLogBufSize = kLogBufMax;
	gConsoleAccum = (KrnldbgLineAccum *)IOMalloc(sizeof(KrnldbgLineAccum) * kMaxAccumCPUs);
	if (gConsoleAccum) memset(gConsoleAccum, 0, sizeof(KrnldbgLineAccum) * kMaxAccumCPUs);
	char *ring = (char *)IOMalloc(gLogBufSize);
	if (ring) memset(ring, 0xFF, gLogBufSize); // no stale NUL sentinels in never-written space
	__c11_atomic_thread_fence(__ATOMIC_RELEASE);
	gLogBuffer = ring;
	if (!gLogBuffer) {
		SYSLOG("krnldbg", "Failed to allocate log buffer size %zu, disabling file logging", gLogBufSize);
		gFileLoggingEnabled = false;
		gMsgBufActive = false;
	} else if (gMsgBufActive) {
		krnldbgPollMsgBuf();
	}
	if (gFileLoggingEnabled) {
		if (gVolumeSearchActive && !gLogReady && (gTargetVolumeName[0] || gTargetBSDName[0])) {
			char pending[256];
			if (gTargetBSDName[0]) {
				snprintf(pending, sizeof(pending), "bsd:%s%s", gTargetBSDName, gTargetRelPath);
			} else {
				snprintf(pending, sizeof(pending), "/Volumes/%s%s", gTargetVolumeName, gTargetRelPath);
			}
			SYSLOG("krnldbg", "Logging active pending=%s interval=%ums threshold=%u buf=%zuKB", pending, gFlushIntervalMs, gFlushThreshold, gLogBufSize/1024);
		} else {
			SYSLOG("krnldbg", "Logging active path=%s interval=%ums threshold=%u buf=%zuKB", gLogFilePath, gFlushIntervalMs, gFlushThreshold, gLogBufSize/1024);
		}
		gLogWorkLoop = IOWorkLoop::workLoop();
		if (gLogWorkLoop) {
			gLogWorkLoop->retain();
			gLogTimer = IOTimerEventSource::timerEventSource(gLogWorkLoop, krnldbgFlushTimer);
			if (gLogTimer && gLogWorkLoop->addEventSource(gLogTimer) == kIOReturnSuccess) {
				gLogTimer->setTimeoutMS(gFlushIntervalMs);
				gLogTimer->enable();
				SYSLOG("krnldbg", "Flush timer started");
			} else {
				SYSLOG("krnldbg", "Failed to start flush timer");
				if (gLogTimer) gLogTimer->release();
				gLogTimer = nullptr;
			}
			if (gMsgBufActive) {
				gMsgPollTimer = IOTimerEventSource::timerEventSource(gLogWorkLoop, [](OSObject *, IOTimerEventSource *) {
					krnldbgPollMsgBuf();
					if (gMsgPollTimer) gMsgPollTimer->setTimeoutMS(gMsgPollCurMs);
				});
				if (gMsgPollTimer && gLogWorkLoop->addEventSource(gMsgPollTimer) == kIOReturnSuccess) {
					gMsgPollTimer->setTimeoutMS(gMsgPollMs);
					gMsgPollTimer->enable();
					SYSLOG("krnldbg", "msgbuf poll timer started (%ums)", gMsgPollMs);
				} else {
					SYSLOG("krnldbg", "Failed to start msgbuf poll timer, polling on flush only");
					if (gMsgPollTimer) gMsgPollTimer->release();
					gMsgPollTimer = nullptr;
				}
			}
			gLogInitTimer = IOTimerEventSource::timerEventSource(gLogWorkLoop, [](OSObject *, IOTimerEventSource *) {
				if (krnldbgShouldAttemptInit()) {
					krnldbgTryInitFile();
				} else {
					// Reschedule quickly until minimum uptime reached
					if (gLogInitTimer) gLogInitTimer->setTimeoutMS(500);
				}
			});
			if (gLogInitTimer && gLogWorkLoop->addEventSource(gLogInitTimer) == kIOReturnSuccess) {
				gLogInitTimer->setTimeoutMS(500);
				gLogInitTimer->enable();
				SYSLOG("krnldbg", "Init timer started");
				// First attempt only after uptime condition met (checked by timer lambda)
			} else {
				SYSLOG("krnldbg", "Failed to start init timer");
				if (gLogInitTimer) gLogInitTimer->release();
				gLogInitTimer = nullptr;
			}
			gLogWorkLoop->release();
		}

		// IOPMrootDomain may not exist yet at early boot; retry on a timer
		IOTimerEventSource *powerRegTimer = IOTimerEventSource::timerEventSource(gLogWorkLoop,
			[](OSObject *, IOTimerEventSource *timer) {
				if (gPowerNotifier) {
					if (timer) {
						timer->cancelTimeout();
						gLogWorkLoop->removeEventSource(timer);
						timer->release();
					}
					return;
				}

				OSDictionary *matching = IOService::serviceMatching("IOPMrootDomain");
				if (matching) {
					IOService *rootDomain = IOService::copyMatchingService(matching);
					matching->release();
					if (rootDomain) {
						gPowerNotifier = rootDomain->registerInterest(gIOPriorityPowerStateInterest,
						                                               krnldbgPowerEventHandler, nullptr, nullptr);
						rootDomain->release();
						if (gPowerNotifier) {
							SYSLOG("krnldbg", "Registered for power events");
							if (timer) {
								timer->cancelTimeout();
								gLogWorkLoop->removeEventSource(timer);
								timer->release();
							}
							return;
						}
					}
				}
				if (timer) timer->setTimeoutMS(2000);
			}
		);
		if (powerRegTimer && gLogWorkLoop && gLogWorkLoop->addEventSource(powerRegTimer) == kIOReturnSuccess) {
			powerRegTimer->setTimeoutMS(1000);  // First attempt after 1 second
			powerRegTimer->enable();
		} else {
			if (powerRegTimer) powerRegTimer->release();
		}
	}
}

void krnldbg::init() {
    SYSLOG("krnldbg", "We debugging the kernel with this one");
    if (checkKernelArgument("-krnldbgdebug")) {
        DBGLOG("krnldbg", "Never really thought you would debug a kext that debugs the kernel that's being debugged");
    }
}

PluginConfiguration ADDPR(config) {
	xStringify(PRODUCT_NAME),
	parseModuleVersion(xStringify(MODULE_VERSION)),
	LiluAPI::AllowNormal | LiluAPI::AllowInstallerRecovery | LiluAPI::AllowSafeMode,
	krnldbgoff,
	arrsize(krnldbgoff),
	krnldbgdebug,
	arrsize(krnldbgdebug),
	krnldbgbeta,
	arrsize(krnldbgbeta),
	KernelVersion::Monterey,
	KernelVersion::Tahoe,
	[]() {
		lilu.onPatcherLoadForce(onPatcherLoad);
		lilu.onKextLoadForce(&kIOHIDFamilyInfo, 1, onIOHIDFamilyLoad);
		lilu.onKextLoadForce(&kAppleEFINVRAMInfo, 1, onAppleEFINVRAMLoad);
		Krnldbg.init();
	}
};
