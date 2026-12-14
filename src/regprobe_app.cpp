// regprobe_app.cpp
// Loads regprobe.ldd, logs the UART/clock registers, brings UART5 up and sends a test
// pattern out of SP2663. Log goes to D:\other\regprobe.log (on the card, readable over
// mass storage) and, once UART5 is up, out of UART5 as well.
//
// Run order matters: the safe reads come first, the writes next, and the large clock-block
// dump last, so if an unexpected abort reboots the phone the log already has the rest.
//
// Baud: the divisor assumes PERIPH_CLK = 13 MHz (13e6 / 16 / 7 = 116071, 115200 -0.75 %).
// If the analyzer sees a different rate, measure one bit of the 'U' (0x55) run:
// clock = 16 * 7 / bit_time. Then fix KDivisor.

#include <e32base.h>
#include <f32file.h>
#include <hal.h>
#include "regprobe.h"
#include "opascan.h"

_LIT(KLogFile, "D:\\other\\regprobe.log");
_LIT(KRomDumpDir, "D:\\other\\");
_LIT(KRomDumpFile, "D:\\other\\rom.bin");   // Z: as mapped, for reverse engineering
const TUint32 KRomSizeMax = 0x04000000;          // sanity limit for the size in the header

const TUint32 KU5ClkX1Y1 = (1 << 8) | 1;   // UART clock = PERIPH_CLK * 1 / 1
const TUint32 KDivisor   = 7;
const TUint32 KLcr8N1    = 0x03;
const TUint32 KFcrEnable = 0x07;           // FIFO on, clear RX and TX FIFOs
const TInt KRepeats = 3;
const TUint32 KScanStep = 0x10000;         // linear→physical map granularity: 64 KB
const TInt KGapUs = 100000;

const TInt KBacklogSize = 4096;

// Writes each line to the log file and, once UART5 is up, to UART5 as well. Lines logged
// before that are kept in a backlog and sent by UartReady().
class TLog
	{
public:
	TLog(RFile& aFile, RRegProbe& aProbe) : iFile(aFile), iProbe(aProbe), iUart(EFalse) {}
	void Line(TRefByValue<const TDesC8> aFmt, ...)
		{
		VA_LIST list;
		VA_START(list, aFmt);
		TBuf8<160> buf;
		buf.FormatList(aFmt, list);
		buf.Append(_L8("\r\n"));
		iFile.Write(buf);
		iFile.Flush();   // keep what we have if the phone resets
		if (iUart)
			Send(buf);
		else if (iBacklog.Length() + buf.Length() <= iBacklog.MaxLength())
			iBacklog.Append(buf);
		}
	void UartReady()
		{
		iUart = ETrue;
		Send(iBacklog);
		iBacklog.Zero();
		}
private:
	void Send(const TDesC8& aData)
		{
		for (TInt at = 0; at < aData.Length(); at += KMaxUartWrite)
			iProbe.UartWrite(aData.Mid(at, Min(KMaxUartWrite, aData.Length() - at)));
		}
private:
	RFile& iFile;
	RRegProbe& iProbe;
	TBool iUart;
	TBuf8<KBacklogSize> iBacklog;
	};

static void Reg(RRegProbe& aProbe, TLog& aLog, const TDesC8& aName, TUint32 aPhys)
	{
	TUint32 v = 0;
	TInt r = aProbe.Peek(aPhys, v);
	if (r == KErrNone)
		aLog.Line(_L8("%-14S %08x = %08x"), &aName, aPhys, v);
	else
		aLog.Line(_L8("%-14S %08x : error %d"), &aName, aPhys, r);
	}

// Reads IER/IIR/LCR/LSR, then DLL/DLM through DLAB, restoring LCR. Skips RBR (read pops RX).
static void DumpUart(RRegProbe& aProbe, TLog& aLog, const TDesC8& aName, TUint32 aBase)
	{
	TUint32 ier = 0, iir = 0, lcr = 0, lsr = 0, dll = 0, dlm = 0;
	TInt r = aProbe.Peek(aBase + KUartIerDlm, ier);
	if (r != KErrNone)
		{
		aLog.Line(_L8("%S %08x: error %d"), &aName, aBase, r);
		return;
		}
	aProbe.Peek(aBase + KUartIirFcr, iir);
	aProbe.Peek(aBase + KUartLcr, lcr);
	aProbe.Peek(aBase + KUartLsr, lsr);
	aProbe.Poke(aBase + KUartLcr, lcr | KLcrDlab);
	aProbe.Peek(aBase + KUartRbrThrDll, dll);
	aProbe.Peek(aBase + KUartIerDlm, dlm);
	aProbe.Poke(aBase + KUartLcr, lcr);
	aLog.Line(_L8("%S %08x: IER %02x IIR %02x LCR %02x LSR %02x DL %04x"),
	          &aName, aBase, ier & 0xFF, iir & 0xFF, lcr & 0xFF, lsr & 0xFF,
	          ((dlm & 0xFF) << 8) | (dll & 0xFF));
	}

static void DumpBlock(RRegProbe& aProbe, TLog& aLog, TUint32 aPhys, TInt aWords)
	{
	TUint32 buf[KMaxPeekWords];
	for (TInt done = 0; done < aWords; done += KMaxPeekWords)
		{
		TInt n = Min(aWords - done, KMaxPeekWords);
		TUint32 at = aPhys + 4 * done;
		TInt r = aProbe.PeekBlock(at, buf, n);
		if (r != KErrNone)
			{
			aLog.Line(_L8("block %08x: error %d"), at, r);
			return;
			}
		for (TInt i = 0; i < n; i += 4)
			aLog.Line(_L8("%08x: %08x %08x %08x %08x"), at + 4 * i,
			          buf[i], buf[i + 1], buf[i + 2], buf[i + 3]);
		}
	}

// Same as DumpBlock, for kernel linear addresses (only use addresses known to be kernel data:
// a mapped page in a no-access domain would still fault).
static void DumpVirt(RRegProbe& aProbe, TLog& aLog, const TDesC8& aName, TUint32 aLin,
                     TInt aWords)
	{
	TUint32 buf[64];
	aWords = Min(aWords, 64);
	TInt r = aProbe.PeekVirt(aLin, buf, aWords);
	aLog.Line(_L8("-- %S @ %08x (%d words): %d"), &aName, aLin, aWords, r);
	if (r != KErrNone)
		return;
	for (TInt i = 0; i + 3 < aWords; i += 4)
		aLog.Line(_L8("%08x: %08x %08x %08x %08x"), aLin + 4 * i,
		          buf[i], buf[i + 1], buf[i + 2], buf[i + 3]);
	}

static void Hal(TLog& aLog, const TDesC8& aName, HALData::TAttribute aAttr)
	{
	TInt v = 0;
	TInt r = HAL::Get(aAttr, v);
	aLog.Line(_L8("HAL %-14S %d (0x%x) r=%d"), &aName, v, v, r);
	}

// Prints the linear→physical map as runs of linearly mapped 64 KB blocks.
static void MemoryMap(RRegProbe& aProbe, TLog& aLog)
	{
	TUint32 buf[KMaxPeekWords];
	TUint32 runLin = 0, runPhys = KPhysInvalid, runLen = 0;
	const TInt KBlocks = 0x10000;   // 4 GB / 64 KB
	for (TInt done = 0; done <= KBlocks; done += KMaxPeekWords)
		{
		TInt n = done < KBlocks ? KMaxPeekWords : 0;
		if (n && aProbe.LinToPhys(done * KScanStep, KScanStep, buf, n) != KErrNone)
			{
			aLog.Line(_L8("LinToPhys failed at %08x"), done * KScanStep);
			return;
			}
		for (TInt i = 0; i <= n; ++i)
			{
			TBool end = (i == n);
			if (end && done < KBlocks)
				break;   // continue the run into the next batch
			TUint32 lin = (done + i) * KScanStep;
			TUint32 phys = end ? KPhysInvalid : buf[i];
			if (runLen && phys == runPhys + runLen && phys != KPhysInvalid)
				{
				runLen += KScanStep;
				continue;
				}
			if (runLen)
				aLog.Line(_L8("  lin %08x-%08x -> phys %08x-%08x %6d KB"),
				          runLin, runLin + runLen - 1, runPhys, runPhys + runLen - 1, runLen >> 10);
			runLin = lin;
			runPhys = phys;
			runLen = (phys == KPhysInvalid) ? 0 : KScanStep;
			}
		}
	}

static void Survey(RRegProbe& aProbe, TLog& aLog)
	{
	aLog.Line(_L8("== cpu"));
	TCpuRegs c;
	TInt r = aProbe.CpuRegs(c);
	aLog.Line(_L8("CpuRegs: %d"), r);
	aLog.Line(_L8("MainId %08x CacheType %08x TCM %08x"), c.iMainId, c.iCacheType, c.iTcmStatus);
	aLog.Line(_L8("Control %08x TTBR %08x DACR %08x FCSE %08x CPSR %08x"),
	          c.iControl, c.iTtbr, c.iDacr, c.iFcsePid, c.iCpsr);

	aLog.Line(_L8("== hal"));
	Hal(aLog, _L8("MachineUid"), HALData::EMachineUid);
	Hal(aLog, _L8("CPUSpeed kHz"), HALData::ECPUSpeed);
	Hal(aLog, _L8("CPUArch"), HALData::ECPUArch);
	Hal(aLog, _L8("MemoryRAM"), HALData::EMemoryRAM);
	Hal(aLog, _L8("MemoryRAMFree"), HALData::EMemoryRAMFree);
	Hal(aLog, _L8("MemoryROM"), HALData::EMemoryROM);
	Hal(aLog, _L8("PageSize"), HALData::EMemoryPageSize);

	aLog.Line(_L8("== kernel"));
	TKernelInfo k;
	r = aProbe.KernelInfo(k);
	aLog.Line(_L8("KernelInfo: %d"), r);
	aLog.Line(_L8("SuperPage %08x RomHeader %08x MachineConfig %08x channel %08x"),
	          k.iSuperPage, k.iRomHeader, k.iMachineConfig, k.iChannel);
	TUint32 p[4];
	TUint32 lins[4] = { k.iSuperPage, k.iRomHeader, k.iMachineConfig, k.iChannel };
	for (TInt i = 0; i < 4; ++i)
		{
		aProbe.LinToPhys(lins[i], 0, &p[i], 1);
		aLog.Line(_L8("  %08x -> phys %08x"), lins[i], p[i]);
		}

	aLog.Line(_L8("== memory map (64 KB granularity)"));
	MemoryMap(aProbe, aLog);

	aLog.Line(_L8("== kernel structures"));
	DumpVirt(aProbe, aLog, _L8("SuperPage"), k.iSuperPage, 64);
	// SSuperPageBase (layout confirmed by iCpuId at +0x40): +0x14 iRamBootData (SRamBank
	// list: base, size, terminated by size 0), +0x18 iRomBootData, +0x2C iMachineData
	TUint32 sp[12];
	if (aProbe.PeekVirt(k.iSuperPage, sp, 12) == KErrNone)
		{
		DumpVirt(aProbe, aLog, _L8("RamBootData"), sp[5], 32);
		DumpVirt(aProbe, aLog, _L8("RomBootData"), sp[6], 32);
		DumpVirt(aProbe, aLog, _L8("MachineData"), sp[11], 64);
		}
	DumpVirt(aProbe, aLog, _L8("MachineConfig"), k.iMachineConfig, 64);
	DumpVirt(aProbe, aLog, _L8("RomHeader"), k.iRomHeader, 64);

	// The HS timer (KPhysHsTimer) is not read: its clock is off (TIMCLK_CTRL 0x400040BC bit 1 = 0)
	// and reading an unclocked block aborts (KERN-EXEC 3 on the 2026-10-08 run).
	aLog.Line(_L8("== watchdog, timers"));
	aLog.Line(_L8("-- WDT"));
	DumpBlock(aProbe, aLog, KPhysWatchdog, 8);
	aLog.Line(_L8("-- MSTIM"));
	DumpBlock(aProbe, aLog, KPhysMsTimer, 16);

	aLog.Line(_L8("== interrupt controllers (ER RSR SR APR / ATR ITR)"));
	aLog.Line(_L8("-- MIC"));
	DumpBlock(aProbe, aLog, KPhysMic, 8);
	aLog.Line(_L8("-- SIC1"));
	DumpBlock(aProbe, aLog, KPhysSic1, 8);
	aLog.Line(_L8("-- SIC2"));
	DumpBlock(aProbe, aLog, KPhysSic2, 8);
	}

// The core ROM image (Z:) exactly as the kernel maps it, to the memory card. Files copied off
// Z: lack the tail of their code (e.g. dspextension.dll's shared-area offset table), the
// mapped image does not. The ROM header holds its own linear address (iRomBase) followed by
// the size; unmapped pages, if any, are written as zeros.
static void RomDump(RRegProbe& aProbe, TLog& aLog, RFs& aFs)
	{
	aLog.Line(_L8("== rom dump"));
	TKernelInfo k;
	TUint32 h[64];
	if (aProbe.KernelInfo(k) != KErrNone || aProbe.PeekVirt(k.iRomHeader, h, 64) != KErrNone)
		{
		aLog.Line(_L8("no ROM header"));
		return;
		}
	TEntry existing;
	if (aFs.Entry(KRomDumpFile, existing) == KErrNone)
		{
		aLog.Line(_L8("rom.bin already on the card, not dumped again"));
		return;
		}
	TUint32 base = 0, size = 0;
	for (TInt i = 16; i < 63; ++i)
		if (h[i] == k.iRomHeader && h[i + 1] > 0x100000 && h[i + 1] <= KRomSizeMax)
			{
			base = h[i];
			size = h[i + 1];
			aLog.Line(_L8("RomHeader word %d: base %08x size %08x"), i, base, size);
			break;
			}
	if (!size)
		{
		aLog.Line(_L8("ROM base/size not found in the header"));
		return;
		}
	aFs.MkDirAll(KRomDumpDir);
	RFile f;
	TInt r = f.Replace(aFs, KRomDumpFile, EFileWrite);
	if (r != KErrNone)
		{
		aLog.Line(_L8("rom.bin: %d"), r);
		return;
		}
	TUint32 buf[KMaxPeekWords];
	TPtrC8 out((const TUint8*)buf, sizeof(buf));
	TInt holes = 0;
	for (TUint32 at = base; at < base + size; at += sizeof(buf))
		{
		if (aProbe.PeekVirt(at, buf, KMaxPeekWords) != KErrNone)
			{
			Mem::FillZ(buf, sizeof(buf));
			++holes;
			}
		r = f.Write(out);
		if (r != KErrNone)
			{
			aLog.Line(_L8("rom.bin write at %08x: %d"), at, r);
			break;
			}
		if (((at - base) & 0xFFFFF) == 0)
			aLog.Line(_L8("rom dump %08x"), at);
		}
	f.Close();
	aLog.Line(_L8("rom dump done: %d unreadable blocks of %d bytes"), holes, sizeof(buf));

	// The DSP driver's state: global object (shared buffer at +0x1B8) and the shared-area
	// offset table at the end of dspextension.dll's code.
	TUint32 obj = 0;
	if (aProbe.PeekVirt(0x64011CE0, &obj, 1) == KErrNone && obj)
		{
		DumpVirt(aProbe, aLog, _L8("dspextension object"), obj, 64);
		DumpVirt(aProbe, aLog, _L8("dspextension object +0x100"), obj + 0x100, 64);
		}
	DumpVirt(aProbe, aLog, _L8("dspextension tail"), 0xF83729D0, 32);
	}

// The DSP while Symbian plays sound: its host-port registers (not REP0-2, reading clears
// them), the audio clock registers, and the shared buffer three times one second apart, to
// D:\other\dspshared1..3.bin. The shared buffer holds the parameter blocks of the last
// messages (use case at 0x810) and the PCM areas, so the snapshots show which area streams.
static void DspSnapshot(RRegProbe& aProbe, TLog& aLog, RFs& aFs)
	{
	aLog.Line(_L8("== dsp snapshot"));
	static const TUint16 apbp[] = { 0x08, 0x0C, 0x10, 0x14, 0x1C, 0x20, 0x28, 0x30 };
	for (TUint i = 0; i < sizeof(apbp) / sizeof(apbp[0]); ++i)
		{
		TUint32 v = 0;
		aProbe.Peek(0x400C0000 + apbp[i], v);
		aLog.Line(_L8("APBP+%02x %04x"), apbp[i], v & 0xFFFF);
		}
	aLog.Line(_L8("-- AUDIOCONFIG 0x400E8000"));
	DumpBlock(aProbe, aLog, 0x400E8000, 0x80 / 4);

	TUint32 obj = 0, shared = 0, phys = KPhysInvalid;
	if (aProbe.PeekVirt(0x64011CE0, &obj, 1) != KErrNone || !obj ||
	    aProbe.PeekVirt(obj + 0x1B8, &shared, 1) != KErrNone || !shared)
		{
		aLog.Line(_L8("no dspextension shared buffer"));
		return;
		}
	aProbe.LinToPhys(shared, 0, &phys, 1);
	aLog.Line(_L8("shared buffer: linear %08x physical %08x"), shared, phys);

	TBuf<32> name;
	TUint32 buf[KMaxPeekWords];
	TPtrC8 out((const TUint8*)buf, sizeof(buf));
	for (TInt n = 1; n <= 3; ++n)
		{
		name.Format(_L("D:\\other\\dspshared%d.bin"), n);
		RFile f;
		if (f.Replace(aFs, name, EFileWrite) != KErrNone)
			continue;
		for (TUint32 off = 0; off < 0x6000; off += sizeof(buf))
			{
			if (aProbe.PeekVirt(shared + off, buf, KMaxPeekWords) != KErrNone)
				Mem::FillZ(buf, sizeof(buf));
			f.Write(out);
			}
		f.Close();
		TUint32 sem = 0;
		aProbe.Peek(0x400C001C, sem);
		aLog.Line(_L8("snapshot %d written, SEM %04x"), n, sem & 0xFFFF);
		User::After(1000000);
		}
	}

// dspcontrolldd's channel object while Symbian plays sound, to D:\other\dspchan<n>.bin. Each
// of its 49 requests has a fixed 24-byte DSP message slot at +0xAC + 24 * request (type byte
// at +8, p0/p1 halfwords at +0xC/+0xE) that keeps the last message sent, so the dump shows
// which messages the audio server used and with which parameters. Found in the kernel heap
// by its vtables, set by the constructor at 0xF83735B8: +0 0xF83760BC, +0x50 0xF8376114.
static void DspChannelScan(RRegProbe& aProbe, TLog& aLog, RFs& aFs)
	{
	aLog.Line(_L8("== dspcontrolldd channel scan"));
	const TUint32 KHeapStart = 0x64000000, KHeapEnd = 0x65000000;
	const TUint32 KVtbl = 0xF83760BC, KVtbl2 = 0xF8376114;
	const TInt KObjWords = 0x800 / 4;
	TUint32 buf[KMaxPeekWords], obj[KObjWords];
	TPtrC8 out((const TUint8*)obj, sizeof(obj));
	TInt found = 0;
	for (TUint32 blk = KHeapStart; blk < KHeapEnd && found < 4; blk += KScanStep)
		{
		TUint32 phys = KPhysInvalid;
		if (aProbe.LinToPhys(blk, 0, &phys, 1) != KErrNone || phys == KPhysInvalid)
			continue;
		for (TUint32 at = blk; at < blk + KScanStep && found < 4; at += sizeof(buf))
			{
			if (aProbe.PeekVirt(at, buf, KMaxPeekWords) != KErrNone)
				continue;
			for (TInt i = 0; i < KMaxPeekWords && found < 4; ++i)
				{
				if (buf[i] != KVtbl)
					continue;
				TUint32 o = at + 4 * i;
				if (aProbe.PeekVirt(o, obj, KMaxPeekWords) != KErrNone ||
				    aProbe.PeekVirt(o + 4 * KMaxPeekWords, obj + KMaxPeekWords,
				                    KObjWords - KMaxPeekWords) != KErrNone ||
				    obj[0x50 / 4] != KVtbl2)
					continue;
				++found;
				TBuf<32> name;
				name.Format(_L("D:\\other\\dspchan%d.bin"), found);
				RFile f;
				TInt r = f.Replace(aFs, name, EFileWrite);
				if (r == KErrNone)
					{
					r = f.Write(out);
					f.Close();
					}
				aLog.Line(_L8("channel object at %08x -> dspchan%d.bin: %d"), o, found, r);
				}
			}
		}
	aLog.Line(_L8("%d channel objects found"), found);
	}

// Trace of the DSP host port and the audio block while Symbian starts playing, to find the
// order of the messages and any register writes around them: for KTraceSeconds the
// registers are polled in a tight loop, and every change is kept with its time (in RAM, to
// keep the loop fast) and logged at the end. Started instead of the normal run when
// D:\other\dsptrace.txt exists: run regprobe, then make the phone play a sound within the
// time. The loop runs at the lowest thread priority, so it only takes the idle time: the UI
// and any app (e.g. the FM radio) keep running. Such an app keeps the loop from sampling
// while it starts up, though, which is when the messages come: so the first message (or
// stream descriptor change) raises the loop to its normal priority for KTraceBoostMs, which
// the sending servers still preempt, as for a ringtone started from outside. Turn off the
// key sounds: each key tone is a message too.
// Not part of the trigger (they change all the time): SEM (dspcontrolldd's 200 Hz tick on
// bit 14) and the audio block's counters at 0x28 and 0x40. REP0-2 are not read (it clears
// them). Also traced, every 16th sample: the GPIO block (G: inputs incl. headset detect,
// GPO outputs) and the DSP parameter area (P: shared + 0x800-0xBFF: FEV, gains, filters,
// message 16/17/18 blocks),
// e.g. for plugging the headphones in during playback; and the clock and power block (S:
// 0x40004000-0x400041FF), for an enable Symbian may write when it wakes the DSP from
// standby (logged with the next change, not a trigger itself: it holds status bits).
_LIT(KTraceTrigger, "D:\\other\\dsptrace.txt");
const TInt KTraceSeconds = 180;
const TInt KTraceBoostMs = 3000;
const TInt KTraceMax = 1500;
const TInt KTraceApbp = 8;
const TInt KTraceAudio = 0x80 / 4;
const TInt KTraceDesc = 8;   // DSP-written stream descriptor at shared + 0x440 (IRAM)
const TInt KTraceGpio = 0x20 / 4;    // GPIO block 0x40028000
const TInt KTraceParam = 0x400 / 4;  // shared + 0x800
const TInt KTraceSyscon = 0x200 / 4; // clock and power block 0x40004000

// The capture area (shared + 0x2C00-0x33FF, raw PCM at 0x2E00 with message 83): a snapshot at
// each DSP message, logged as the words that changed since the one before (what Symbian
// writes there before starting a capture), and for the first semaphore 6 events (the DSP's
// capture signal) the ranges of words the DSP wrote since the event before (the layout).
const TUint32 KCapOff = 0x2C00;
const TInt KCapWords = 0x800 / 4;
const TInt KCapMsgSnaps = 24;
const TInt KCapEvents = 200;
const TInt KCapRuns = 6;
const TUint16 KCapSem = 1 << 6;

struct TCapEvent
	{
	TUint32 iTime;
	TUint16 iCount;
	TUint16 iRun[KCapRuns][2];	// word offsets from KCapOff, end exclusive
	};

struct TCapSnap
	{
	TUint32 iTime;
	TUint16 iCmd0;
	TUint32 iWords[KCapWords];
	};

struct TTraceEntry
	{
	TUint32 iTime;
	TUint16 iApbp[KTraceApbp];
	TUint32 iAudio[KTraceAudio];
	TUint32 iDesc[KTraceDesc];
	TUint32 iGpio[KTraceGpio];
	TUint32 iParam[KTraceParam];
	TUint32 iSyscon[KTraceSyscon];
	};

// Appends " <tag><offset>=<value>" for each word that differs from aPrev (all if no aPrev),
// logging and restarting the line when it gets full.
static void AppendWords(TLog& aLog, TDes8& aLine, const TDesC8& aTag, TUint32 aBase,
                        const TUint32* aCur, const TUint32* aPrev, TInt aCount)
	{
	for (TInt i = 0; i < aCount; ++i)
		if (!aPrev || aCur[i] != aPrev[i])
			{
			if (aLine.Length() > aLine.MaxLength() - 24)
				{
				aLog.Line(_L8("%S"), &aLine);
				aLine.Copy(_L8("           "));
				}
			aLine.AppendFormat(_L8(" %S%03x=%x"), &aTag, aBase + i * 4, aCur[i]);
			}
	}

static void DspTrace(RRegProbe& aProbe, TLog& aLog)
	{
	// PADR: the host port's address register keeps the last DSP memory address written
	// through PDATA (e.g. the DSP's PMU at 0x8086 on a resume)
	static const TUint8 apbp[KTraceApbp] = { 0x08, 0x0C, 0x14, 0x20, 0x28, 0x30, 0x1C, 0x04 };
	static const char* const names[KTraceApbp] = { "PCFG", "PSTS", "PMASK", "CMD0", "CMD1",
	                                                "CMD2", "SEM", "PADR" };
	const TInt KSem = 6;
	TTraceEntry cur;
	TTraceEntry* e = new TTraceEntry[KTraceMax];
	if (!e)
		{
		aLog.Line(_L8("dsptrace: no memory"));
		return;
		}
	// The shared buffer (internal SRAM) by its kernel linear address: EPeekBlock only maps
	// the I/O range.
	TUint32 obj = 0, shared = 0;
	if (aProbe.PeekVirt(0x64011CE0, &obj, 1) != KErrNone || !obj ||
	    aProbe.PeekVirt(obj + 0x1B8, &shared, 1) != KErrNone)
		shared = 0;
	Mem::FillZ(&cur, sizeof(cur));
	TCapSnap* snaps = new TCapSnap[KCapMsgSnaps];
	TCapEvent* capEv = new TCapEvent[KCapEvents];
	TUint32* capPrev = new TUint32[KCapWords];
	TUint32* capCur = new TUint32[KCapWords];
	TInt nSnaps = 0, nCap = 0, sem6 = 0;
	TUint16 prevSem = 0;
	if (!snaps || !capEv || !capPrev || !capCur)
		{
		aLog.Line(_L8("dsptrace: no memory for the capture area"));
		delete[] snaps;
		delete[] capEv;
		delete[] capPrev;
		delete[] capCur;
		snaps = NULL;
		capEv = NULL;
		capPrev = capCur = NULL;
		}
	else if (shared)
		aProbe.PeekVirt(shared + KCapOff, capPrev, KCapWords);
	TInt freq = 0;
	HAL::Get(HALData::EFastCounterFrequency, freq);
	aLog.Line(_L8("== dsptrace: %d s, start playback now (fast counter %d Hz)"), KTraceSeconds,
	          freq);
	// At the foreground app's priority, the loop would keep every other app from running.
	RThread thread;
	TThreadPriority priority = thread.Priority();
	thread.SetPriority(EPriorityAbsoluteVeryLow);
	TUint32 start = User::FastCounter();
	TUint32 end = start + (TUint32)freq * KTraceSeconds;
	TUint32 boostEnd = 0;
	TBool boosted = EFalse;
	TInt n = 0, samples = 0, boosts = 0;
	while ((TInt32)(User::FastCounter() - end) < 0 && n < KTraceMax)
		{
		if (boosted && (TInt32)(User::FastCounter() - boostEnd) >= 0)
			{
			thread.SetPriority(EPriorityAbsoluteVeryLow);
			boosted = EFalse;
			}
		for (TInt i = 0; i < KTraceApbp; ++i)
			{
			TUint32 v = 0;
			aProbe.Peek(0x400C0000 + apbp[i], v);
			cur.iApbp[i] = (TUint16)v;
			}
		// The LDD keeps one page mapped: the audio block (another page) only every 16th
		// sample, so the host port is polled without remapping in between.
		if ((samples & 15) == 0)
			{
			aProbe.PeekBlock(0x400E8000, cur.iAudio, KTraceAudio);
			aProbe.PeekBlock(0x40028000, cur.iGpio, KTraceGpio);
			aProbe.PeekBlock(0x40004000, cur.iSyscon, KTraceSyscon);
			if (shared)
				aProbe.PeekVirt(shared + 0x800, cur.iParam, KTraceParam);
			}
		if (shared)
			aProbe.PeekVirt(shared + 0x440, cur.iDesc, KTraceDesc);
		cur.iTime = User::FastCounter() - start;
		++samples;
		// capture signal: which words the DSP wrote since the last one
		TUint16 sem = cur.iApbp[KSem];
		if ((sem & KCapSem) && !(prevSem & KCapSem))
			{
			++sem6;
			if (capEv && shared && nCap < KCapEvents &&
			    aProbe.PeekVirt(shared + KCapOff, capCur, KCapWords) == KErrNone)
				{
				TCapEvent& ev = capEv[nCap++];
				ev.iTime = cur.iTime;
				ev.iCount = 0;
				TInt runStart = -1, last = -10;
				for (TInt w = 0; w <= KCapWords; ++w)
					{
					TBool diff = w < KCapWords && capCur[w] != capPrev[w];
					if (diff && runStart < 0)
						runStart = w;
					if (diff)
						last = w;
					if (runStart >= 0 && (w == KCapWords || (!diff && w - last > 2)))
						{
						if (ev.iCount < KCapRuns)
							{
							ev.iRun[ev.iCount][0] = (TUint16)runStart;
							ev.iRun[ev.iCount][1] = (TUint16)(last + 1);
							}
						++ev.iCount;
						runStart = -1;
						}
					}
				Mem::Copy(capPrev, capCur, KCapWords * 4);
				}
			}
		prevSem = sem;
		TBool changed = (n == 0);
		if (!changed)
			{
			const TTraceEntry& p = e[n - 1];
			for (TInt i = 0; i < KTraceApbp && !changed; ++i)
				changed = i != KSem && cur.iApbp[i] != p.iApbp[i];
			for (TInt i = 0; i < KTraceAudio && !changed; ++i)
				changed = i != 0x28 / 4 && i != 0x40 / 4 && cur.iAudio[i] != p.iAudio[i];
			// the descriptor's first word only (the rest holds counters)
			if (!changed && (cur.iDesc[0] != p.iDesc[0] || cur.iDesc[2] != p.iDesc[2]))
				changed = ETrue;
			// The inputs (GPIO word 0) are no trigger: bit 26 toggles every few ms on its
			// own, the modem link's bits 5 (CTS) and 18 whenever Symbian talks to the modem,
			// bit 28 every 3 ms while the voice recorder records; they filled the trace.
			// Logged with the next change.
			for (TInt i = 1; i < KTraceGpio && !changed; ++i)
				changed = cur.iGpio[i] != p.iGpio[i];
			if (!changed)
				changed = Mem::Compare((const TUint8*)cur.iParam, sizeof(cur.iParam),
				                       (const TUint8*)p.iParam, sizeof(p.iParam)) != 0;
			}
		if (changed)
			{
			// a message or the stream descriptor: the rest of the sequence follows
			if (n > 0)
				{
				const TTraceEntry& p = e[n - 1];
				TBool msg = cur.iDesc[0] != p.iDesc[0] || cur.iDesc[2] != p.iDesc[2];
				for (TInt i = 3; i <= 5 && !msg; ++i)
					msg = cur.iApbp[i] != p.iApbp[i];
				// the capture area at every message
				if (msg && snaps && shared && nSnaps < KCapMsgSnaps &&
				    aProbe.PeekVirt(shared + KCapOff, snaps[nSnaps].iWords, KCapWords) ==
				    KErrNone)
					{
					snaps[nSnaps].iTime = cur.iTime;
					snaps[nSnaps].iCmd0 = cur.iApbp[3];
					++nSnaps;
					}
				if (msg && !boosted)
					{
					thread.SetPriority(priority);
					boosted = ETrue;
					boostEnd = User::FastCounter() + (TUint32)freq / 1000 * KTraceBoostMs;
					++boosts;
					}
				}
			e[n++] = cur;
			}
		}
	thread.SetPriority(priority);
	aLog.Line(_L8("dsptrace: %d samples, %d changes (%d max), %d boosts"), samples, n,
	          KTraceMax, boosts);
	for (TInt k = 0; k < n; ++k)
		{
		TBuf8<136> line;   // TLog::Line formats into 160 bytes, CR LF included
		line.Format(_L8("%8u us"), (TUint32)((TUint64)e[k].iTime * 1000000 / (freq ? freq : 1)));
		for (TInt i = 0; i < KTraceApbp; ++i)
			if (k == 0 || e[k].iApbp[i] != e[k - 1].iApbp[i])
				{
				TPtrC8 name((const TUint8*)names[i]);
				line.AppendFormat(_L8(" %S=%04x"), &name, e[k].iApbp[i]);
				}
		const TTraceEntry* prev = k ? &e[k - 1] : NULL;
		AppendWords(aLog, line, _L8("A"), 0, e[k].iAudio, prev ? prev->iAudio : NULL,
		            KTraceAudio);
		AppendWords(aLog, line, _L8("G"), 0, e[k].iGpio, prev ? prev->iGpio : NULL,
		            KTraceGpio);
		AppendWords(aLog, line, _L8("P"), 0x800, e[k].iParam, prev ? prev->iParam : NULL,
		            KTraceParam);
		AppendWords(aLog, line, _L8("S"), 0, e[k].iSyscon, prev ? prev->iSyscon : NULL,
		            KTraceSyscon);
		if (k == 0 || e[k].iDesc[0] != e[k - 1].iDesc[0] || e[k].iDesc[2] != e[k - 1].iDesc[2])
			{
			aLog.Line(_L8("%S"), &line);
			line.Format(_L8("            D440=%08x %08x %08x %08x"), e[k].iDesc[0],
			            e[k].iDesc[1], e[k].iDesc[2], e[k].iDesc[3]);
			}
		aLog.Line(_L8("%S"), &line);
		}
	delete[] e;

	// the capture area at the messages: the words that changed since the snapshot before
	TUint32 div = freq ? (TUint32)freq : 1;
	aLog.Line(_L8("== capture area (shared + 0x%x) at %d messages"), KCapOff, nSnaps);
	for (TInt k = 0; k < nSnaps; ++k)
		{
		TBuf8<136> line;
		line.Format(_L8("%8u us CMD0=%04x"), (TUint32)((TUint64)snaps[k].iTime * 1000000 / div),
		            snaps[k].iCmd0);
		AppendWords(aLog, line, _L8("C"), KCapOff, snaps[k].iWords,
		            k ? snaps[k - 1].iWords : NULL, k ? KCapWords : 0);
		aLog.Line(_L8("%S"), &line);
		}
	if (nSnaps)
		{
		// the first one in full, as the area looked before
		TBuf8<136> line(_L8("first snapshot:"));
		AppendWords(aLog, line, _L8("C"), KCapOff, snaps[0].iWords, NULL, KCapWords);
		aLog.Line(_L8("%S"), &line);
		}
	aLog.Line(_L8("== semaphore 6: %d rising edges seen, written ranges at the first %d"),
	          sem6, nCap);
	for (TInt k = 0; k < nCap; ++k)
		{
		TBuf8<136> line;
		line.Format(_L8("%8u us %d:"), (TUint32)((TUint64)capEv[k].iTime * 1000000 / div),
		            capEv[k].iCount);
		for (TInt r = 0; r < capEv[k].iCount && r < KCapRuns; ++r)
			line.AppendFormat(_L8(" %x-%x"), KCapOff + capEv[k].iRun[r][0] * 4,
			                  KCapOff + capEv[k].iRun[r][1] * 4);
		aLog.Line(_L8("%S"), &line);
		}
	delete[] snaps;
	delete[] capEv;
	delete[] capPrev;
	delete[] capCur;
	aLog.Line(_L8("== dsptrace done"));
	}

// All of Symbian's RAM to the memory card, one file per bank (D:\other\ram_<base>.bin), for
// finding state that lives in other processes, e.g. BServer's table of modem (OPA) objects.
// The banks are read from the super page (iRamBootData: base, size, ..., ended by size 0).
// Started instead of the normal run when D:\other\ramdump.txt exists.
_LIT(KRamDumpTrigger, "D:\\other\\ramdump.txt");

static void RamDump(RRegProbe& aProbe, TLog& aLog, RFs& aFs)
	{
	aLog.Line(_L8("== ram dump"));
	TKernelInfo k;
	TUint32 sp[12], banks[16];
	if (aProbe.KernelInfo(k) != KErrNone || aProbe.PeekVirt(k.iSuperPage, sp, 12) != KErrNone ||
	    aProbe.PeekVirt(sp[5], banks, 16) != KErrNone)
		{
		aLog.Line(_L8("no RAM bank list"));
		return;
		}
	TUint32* buf = new TUint32[KMaxRamWords];
	if (!buf)
		{
		aLog.Line(_L8("no memory"));
		return;
		}
	TPtrC8 out((const TUint8*)buf, KMaxRamWords * sizeof(TUint32));
	for (TInt i = 0; i + 1 < 16 && banks[i + 1]; i += 2)
		{
		TUint32 base = banks[i], size = banks[i + 1];
		aLog.Line(_L8("bank %08x size %08x"), base, size);
		TBuf<40> name;
		name.Format(_L("D:\\other\\ram_%08x.bin"), base);
		RFile f;
		TInt r = f.Replace(aFs, name, EFileWrite);
		if (r != KErrNone)
			{
			aLog.Line(_L8("ram file: %d"), r);
			break;
			}
		TInt bad = 0;
		for (TUint32 at = base; at < base + size && r == KErrNone; at += out.Length())
			{
			if (aProbe.PeekRam(at, buf, KMaxRamWords) != KErrNone)
				{
				Mem::FillZ(buf, out.Length());
				++bad;
				}
			r = f.Write(out);
			if (((at - base) & 0x3FFFFF) == 0)
				aLog.Line(_L8("ram dump %08x"), at);
			}
		f.Close();
		aLog.Line(_L8("bank done: write %d, %d unreadable blocks"), r, bad);
		}
	delete[] buf;
	}

// The modem's OPA objects for Linux: D:\other\opa.txt (see opascan.cpp), and then what
// BServer recently asked them. Started instead of the normal run when D:\other\opascan.txt
// exists. linuxhandover writes opa.txt itself before every handover.
_LIT(KOpaScanTrigger, "D:\\other\\opascan.txt");

// What BServer recently asked the modem: its request PDUs (INVOKE: 8, session, request id,
// stub, 0, method, arguments) stay in freed heap buffers until reused. Every place in RAM
// where an INVOKE starts with one of the proxies' session and stub goes to
// D:\other\opa_req.txt: <pass> <phys> <IID, first 4 bytes> <request id> <method> and the
// next 32 bytes (the arguments, and whatever follows them). Halfword steps: in a CAIF
// payload the PDU follows the channel and segment bytes. Records whose "method" is not a
// small number are other structures that start the same way, and are left out. The scan
// repeats for KOpaReqSeconds (a pass takes about 10 s), so that something done while
// regprobe runs (e.g. plugging in USB, to see which calls start the charging: the log
// says when) is caught before its buffers are reused.
_LIT(KOpaReqFile, "D:\\other\\opa_req.txt");
const TInt KOpaMaxRequests = 20000;
const TInt KOpaReqSeconds = 60;
const TUint32 KOpaMaxMethod = 0x100;
const TUint32 KOpaInvoke = 8;
const TInt KOpaReqBytes = 24 + 32;   // header + method, then 32 bytes

static TUint32 Le32(const TUint8* aP)
	{
	return aP[0] | aP[1] << 8 | aP[2] << 16 | (TUint32)aP[3] << 24;
	}

static void OpaRequestScan(RRegProbe& aProbe, TLog& aLog, RFs& aFs, const TUint32* aBanks,
                           TUint32* aBuf, const TOpaProxy* aProxies, TInt aCount)
	{
	RFile f;
	if (f.Replace(aFs, KOpaReqFile, EFileWrite) != KErrNone)
		{
		aLog.Line(_L8("opa_req file failed"));
		return;
		}
	TInt found = 0;
	aLog.Line(_L8("request scan for %d s: plug USB in (or do what is to be traced) now"),
	          KOpaReqSeconds);
	TTime start, now;
	TTimeIntervalSeconds secs;
	start.UniversalTime();
	TInt pass = 0;
	do
		{
		++pass;
		aLog.Line(_L8("request scan pass %d"), pass);
		for (TInt i = 0; i + 1 < 16 && aBanks[i + 1] && found < KOpaMaxRequests; i += 2)
			{
			TUint32 base = aBanks[i], size = aBanks[i + 1];
			for (TUint32 at = base; at < base + size && found < KOpaMaxRequests;
			     at += KMaxRamWords * 4)
				{
				if (aProbe.PeekRam(at, aBuf, KMaxRamWords) != KErrNone)
					continue;
				const TUint8* b = (const TUint8*)aBuf;
				for (TInt off = 0; off + 8 <= KMaxRamWords * 4; off += 2)
					{
					if (Le32(b + off) != KOpaInvoke)
						continue;
					TUint32 req[(KOpaReqBytes + 3) / 4 + 1];
					TUint32 phys = at + off;
					const TUint8* p = b + off;
					// all of it in this block: check session and stub before reading more
					TBool inside = off + KOpaReqBytes <= KMaxRamWords * 4;
					if (!inside)
						{
						// read from the word boundary, then pick the PDU out of it
						if (OpaReadRam(aProbe, phys & ~3u, req, sizeof(req) / 4) != KErrNone)
							continue;
						p = (const TUint8*)req + (phys & 3);
						}
					TUint32 session = Le32(p + 4), stub = Le32(p + 12);
					TInt n;
					for (n = 0; n < aCount; ++n)
						if (aProxies[n].iSession == session && aProxies[n].iStub == stub)
							break;
					if (n == aCount || Le32(p + 20) >= KOpaMaxMethod)
						continue;
					TBuf8<192> line;
					const TUint8* iid = (const TUint8*)&aProxies[n].iIid;
					line.Format(_L8("%d %08x %02x%02x%02x%02x req %08x method %d:"), pass, phys,
					            iid[0], iid[1], iid[2], iid[3], Le32(p + 8), Le32(p + 20));
					for (TInt k = 24; k < KOpaReqBytes; ++k)
						line.AppendFormat(_L8(" %02x"), p[k]);
					line.Append(_L8("\r\n"));
					f.Write(line);
					++found;
					}
				}
			}
		now.UniversalTime();
		}
	while (now.SecondsFrom(start, secs) == KErrNone && secs.Int() < KOpaReqSeconds &&
	       found < KOpaMaxRequests);
	f.Close();
	aLog.Line(_L8("%d requests in %d passes in D:\\other\\opa_req.txt"), found, pass);
	}

// Time-resolved version of the request scan: D:\other\opawatch.txt starts it (instead of the
// normal run). One full pass finds the 4 KB blocks that hold request PDUs (BServer's heap,
// whose freed cells the next requests reuse); then the whole range from the lowest to the
// highest of them, 64 KB more on each side (at most KOpaWatchMaxBlocks blocks, else only
// those blocks and their neighbours), is read over and over for KOpaWatchSeconds: a
// request written anywhere in that heap is caught. Every PDU that is new at its place
// (other request id, method or arguments) goes to D:\other\opa_watch.txt with the time in
// ms since the watch began: <ms> <phys>[ F] <IID, first 4 bytes> s <session> stub <stub>
// req <id> method <m>: 128 bytes (enough for IAudioDevice method 21's whole profile path;
// session and stub tell which object of an interface it is, as opa.txt lists them). "F": the request is inside a CAIF frame (0x16 0x00 before it), i.e. in a link layer
// transmit buffer, whose blocks are watched as well: every frame on its way to the modem.
// The first pass's PDUs are written with ms "base". Meant for one event, e.g. plugging in
// USB: the sequence of calls it causes, in order.
_LIT(KOpaWatchTrigger, "D:\\other\\opawatch.txt");
_LIT(KOpaWatchFile, "D:\\other\\opa_watch.txt");
const TInt KOpaWatchSeconds = 180;
const TInt KOpaWatchMaxBlocks = 1024;	// 4 MB
const TInt KOpaWatchMaxSeen = 4096;
const TInt KOpaWatchMaxFrameBlocks = 48;
const TInt KOpaWatchBytes = 24 + 128;	// header + method, then 128 bytes (the scan prints 32)
// A request near a block's end runs into the next block: its first words, read on demand
const TInt KOpaTailWords = 64;

_LIT8(KFramedMark, " F");
_LIT8(KNoMark, "");

struct TOpaSeen
	{
	TUint32 iPhys, iReq, iMethod, iSum;
	};

// The request PDUs that start in one block read into aBuf (KMaxRamWords words, room for
// KOpaTailWords more): for each, if it is new at its place, a log line. One whose arguments
// run past the block gets the next block's first words, read then. aMs < 0 writes "base".
static TInt OpaWatchBlock(RRegProbe& aProbe, RFile& aFile, TUint32 aAt, TUint32* aBuf,
                          const TOpaProxy* aProxies, TInt aCount, TOpaSeen* aSeen,
                          TInt& aSeenCount, TInt aMs, TInt* aFramed = NULL)
	{
	TInt logged = 0;
	TBool tail = EFalse;
	const TUint8* b = (const TUint8*)aBuf;
	for (TInt off = 0; off + 24 <= KMaxRamWords * 4; off += 2)
		{
		if (Le32(b + off) != KOpaInvoke)
			continue;
		const TUint8* p = b + off;
		TUint32 session = Le32(p + 4), stub = Le32(p + 12), method = Le32(p + 20);
		TInt n;
		for (n = 0; n < aCount; ++n)
			if (aProxies[n].iSession == session && aProxies[n].iStub == stub)
				break;
		if (n == aCount || method >= KOpaMaxMethod)
			continue;
		if (off + KOpaWatchBytes > KMaxRamWords * 4 && !tail)
			{
			if (aProbe.PeekRam(aAt + KMaxRamWords * 4, aBuf + KMaxRamWords,
			                   KOpaTailWords) != KErrNone)
				Mem::FillZ(aBuf + KMaxRamWords, KOpaTailWords * 4);
			tail = ETrue;
			}
		// Inside a CAIF frame (channel 0x16, 0x00 before it): a link layer transmit buffer
		// (CAIF mux, bridge driver), not BServer's heap
		TBool framed = off >= 2 && b[off - 2] == 0x16 && b[off - 1] == 0x00;
		if (framed && aFramed)
			++*aFramed;
		TUint32 phys = aAt + off, req = Le32(p + 8), sum = 0;
		for (TInt k = 24; k < KOpaWatchBytes; ++k)
			sum = sum * 31 + p[k];
		TInt i;
		for (i = 0; i < aSeenCount; ++i)
			if (aSeen[i].iPhys == phys)
				break;
		if (i < aSeenCount && aSeen[i].iReq == req && aSeen[i].iMethod == method &&
		    aSeen[i].iSum == sum)
			continue;
		if (i == aSeenCount)
			{
			if (aSeenCount == KOpaWatchMaxSeen)
				continue;
			++aSeenCount;
			}
		aSeen[i].iPhys = phys;
		aSeen[i].iReq = req;
		aSeen[i].iMethod = method;
		aSeen[i].iSum = sum;
		TBuf8<600> line;
		const TUint8* iid = (const TUint8*)&aProxies[n].iIid;
		if (aMs < 0)
			line.Copy(_L8("base"));
		else
			line.Format(_L8("%d"), aMs);
		line.AppendFormat(_L8(" %08x%S %02x%02x%02x%02x s %08x stub %08x req %08x method %d:"),
		                  phys, framed ? &KFramedMark() : &KNoMark(), iid[0], iid[1], iid[2],
		                  iid[3], session, stub, req, method);
		for (TInt k = 24; k < KOpaWatchBytes; ++k)
			line.AppendFormat(_L8(" %02x"), p[k]);
		line.Append(_L8("\r\n"));
		aFile.Write(line);
		aFile.Flush();	// on the card at once: a watch may end with the phone switching off
		++logged;
		}
	return logged;
	}

static void OpaWatch(RRegProbe& aProbe, TLog& aLog, RFs& aFs)
	{
	aLog.Line(_L8("== opa watch"));
	TUint32 banks[16];
	if (OpaRamBanks(aProbe, banks) != KErrNone)
		{
		aLog.Line(_L8("no RAM bank list"));
		return;
		}
	TUint32* buf = new TUint32[KMaxRamWords + KOpaTailWords];
	TOpaProxy* proxies = new TOpaProxy[KOpaMaxProxies];
	TUint32* blocks = new TUint32[KOpaWatchMaxBlocks];
	TOpaSeen* seen = new TOpaSeen[KOpaWatchMaxSeen];
	RFile f;
	if (!buf || !proxies || !blocks || !seen ||
	    f.Replace(aFs, KOpaWatchFile, EFileWrite) != KErrNone)
		{
		aLog.Line(_L8("no memory or no file"));
		delete[] buf;
		delete[] proxies;
		delete[] blocks;
		delete[] seen;
		return;
		}
	TInt count = Min(OpaScanProxies(aProbe, aFs, banks, proxies, NULL), KOpaMaxProxies);
	aLog.Line(_L8("%d proxies"), count);
	TInt nblocks = 0, nseen = 0, base = 0, nframe = 0;
	TUint32 frameBlocks[KOpaWatchMaxFrameBlocks];
	const TUint32 KBlock = KMaxRamWords * 4;
	TUint32 lowest = 0xffffffff, highest = 0;
	// The full pass: blocks with request PDUs, and their neighbours
	for (TInt i = 0; i + 1 < 16 && banks[i + 1] && count > 0; i += 2)
		for (TUint32 at = banks[i]; at < banks[i] + banks[i + 1]; at += KBlock)
			{
			if (aProbe.PeekRam(at, buf, KMaxRamWords) != KErrNone)
				continue;
			TInt framedHere = 0;
			TInt found = OpaWatchBlock(aProbe, f, at, buf, proxies, count, seen, nseen, -1,
			                           &framedHere);
			base += found;
			for (TInt d = -1; framedHere > 0 && d <= 1; ++d)
				{
				TUint32 blk = at + d * KBlock;
				TInt k;
				for (k = 0; k < nframe && frameBlocks[k] != blk; ++k)
					;
				if (k == nframe && nframe < KOpaWatchMaxFrameBlocks)
					frameBlocks[nframe++] = blk;
				}
			if (found > 0)
				{
				lowest = Min(lowest, at);
				highest = Max(highest, at);
				}
			for (TInt d = -1; found > 0 && d <= 1; ++d)
				{
				TUint32 blk = at + d * KBlock;
				TInt k;
				for (k = 0; k < nblocks && blocks[k] != blk; ++k)
					;
				if (k == nblocks && nblocks < KOpaWatchMaxBlocks)
					blocks[nblocks++] = blk;
				}
			}
	// The whole range instead, if it fits
	const TUint32 KMargin = 16 * KBlock;
	if (base > 0 && (highest - lowest) / KBlock + 1 + 2 * 16 <= (TUint32)KOpaWatchMaxBlocks)
		{
		TUint32 from = lowest > KMargin ? lowest - KMargin : 0;
		nblocks = 0;
		for (TUint32 at = from; at <= highest + KMargin; at += KBlock)
			blocks[nblocks++] = at;
		aLog.Line(_L8("watch range %08x-%08x"), from, highest + KMargin + KBlock);
		}
	// And the link layer's transmit buffers (requests inside CAIF frames)
	for (TInt j = 0; j < nframe; ++j)
		{
		TInt k;
		for (k = 0; k < nblocks && blocks[k] != frameBlocks[j]; ++k)
			;
		if (k == nblocks && nblocks < KOpaWatchMaxBlocks)
			blocks[nblocks++] = frameBlocks[j];
		aLog.Line(_L8("frame block %08x"), frameBlocks[j]);
		}
	aLog.Line(_L8("watch %d blocks (%d PDUs at the start) for %d s: plug USB in now"),
	          nblocks, base, KOpaWatchSeconds);
	TTime start, now;
	start.UniversalTime();
	TInt rounds = 0, logged = 0;
	TInt64 us = 0;
	do
		{
		now.UniversalTime();
		us = now.MicroSecondsFrom(start).Int64();
		for (TInt k = 0; k < nblocks; ++k)
			if (aProbe.PeekRam(blocks[k], buf, KMaxRamWords) == KErrNone)
				logged += OpaWatchBlock(aProbe, f, blocks[k], buf, proxies, count, seen,
				                        nseen, (TInt)(us / 1000));
		++rounds;
		}
	while (us < (TInt64)KOpaWatchSeconds * 1000000);
	f.Close();
	aLog.Line(_L8("%d new PDUs in %d rounds (%d ms per round) in D:\\other\\opa_watch.txt"),
	          logged, rounds, rounds ? (TInt)(us / 1000 / rounds) : 0);
	delete[] buf;
	delete[] proxies;
	delete[] blocks;
	delete[] seen;
	}

// Every frame Symbian sends the modem: D:\other\framewatch.txt starts it (instead of the
// normal run). The link layer's transmit buffers sit at the same physical addresses in every
// boot so far (found by the request watch: OPA requests inside CAIF frames at 0x80857b8e,
// 0x80859dc8 and 0x80860e58, i.e. frames from 4 bytes before). Only those are read, every
// few ms for KFrameWatchSeconds, and whenever one changes its first KFrameBytes go to
// D:\other\frame_watch.txt: <ms> <buffer> <hex>, whatever channel or protocol the frame
// carries (CAIF control, AT, OPA, ...). Light enough not to slow Symbian down.
_LIT(KFrameWatchTrigger, "D:\\other\\framewatch.txt");
_LIT(KFrameWatchFile, "D:\\other\\frame_watch.txt");
const TInt KFrameWatchSeconds = 120;
const TInt KFrameWords = 24;	// 96 bytes from the frame start
const TUint32 KFrameBufs[] = { 0x80857b8a, 0x80859dc4, 0x80860e54 };
const TInt KNumFrameBufs = sizeof(KFrameBufs) / sizeof(KFrameBufs[0]);

static void FrameWatch(RRegProbe& aProbe, TLog& aLog, RFs& aFs)
	{
	aLog.Line(_L8("== frame watch"));
	RFile f;
	if (f.Replace(aFs, KFrameWatchFile, EFileWrite) != KErrNone)
		{
		aLog.Line(_L8("no file"));
		return;
		}
	TUint32 last[KNumFrameBufs][KFrameWords];
	TUint32 cur[KFrameWords + 1];
	Mem::FillZ(last, sizeof(last));
	aLog.Line(_L8("frame watch for %d s: plug USB in now"), KFrameWatchSeconds);
	TTime start, now;
	start.UniversalTime();
	TInt rounds = 0, logged = 0;
	TInt64 us = 0;
	do
		{
		now.UniversalTime();
		us = now.MicroSecondsFrom(start).Int64();
		for (TInt i = 0; i < KNumFrameBufs; ++i)
			{
			// word aligned read around the (halfword aligned) frame start
			TUint32 at = KFrameBufs[i] & ~3u;
			if (OpaReadRam(aProbe, at, cur, KFrameWords + 1) != KErrNone)
				continue;
			const TUint8* p = (const TUint8*)cur + (KFrameBufs[i] & 3);
			if (Mem::Compare((const TUint8*)last[i], KFrameWords * 4, p, KFrameWords * 4) == 0)
				continue;
			Mem::Copy(last[i], p, KFrameWords * 4);
			TBuf8<16 + 3 * KFrameWords * 4> line;
			line.Format(_L8("%d %08x"), (TInt)(us / 1000), KFrameBufs[i]);
			for (TInt k = 0; k < KFrameWords * 4; ++k)
				line.AppendFormat(_L8(" %02x"), p[k]);
			line.Append(_L8("\r\n"));
			f.Write(line);
			++logged;
			}
		++rounds;
		User::After(2000);
		}
	while (us < (TInt64)KFrameWatchSeconds * 1000000);
	f.Close();
	aLog.Line(_L8("%d frames in %d rounds in D:\\other\\frame_watch.txt"), logged, rounds);
	}

// Register watches: a trigger file on the card starts one (checked first). A table of
// registers is read every KPeriodUs for KSeconds, and whenever one changes (bits outside its
// mask do not count) all of them go to the log: <ms> <values in table order>.
struct TWatchReg
	{
	TUint32 iAddr;
	TUint32 iMask;	// bits that count as a change
	};
struct TWatch
	{
	const TText* iTrigger;
	const TText* iFile;
	const TWatchReg* iRegs;
	TInt iCount;
	TInt iSeconds;
	TInt iPeriodUs;
	const char* iHint;
	};
const TInt KMaxWatchRegs = 48;

// USB charging (found: Symbian raises GPO_13 = the modem's USB_CH at each plug-in): clock and
// GPIO registers every 2 ms. GPI_05 (modem CTS) toggles all the time.
const TWatchReg KRegWatch[] =
	{
	{ 0x40004064, ~0u },		// USB_CTRL
	{ 0x40004080, ~0u },		// MS_CTRL (MS/SD clock)
	{ 0x400040B8, ~0u },		// PWM_CLK_CTRL
	{ 0x400040C4, ~0u },		// SPI_CTRL: SPI2_CLK = HS_RST#, SPI2_DATIO = HS_INHIBIT
	{ 0x4005C000, ~0u },		// PWM1_CTRL: PWM_OUT1 next to HS_POW in the schematic
	{ 0x40028000, ~(1u << 5) },	// P3_INP_STATE (GPI_02 = HS/FS#)
	{ 0x4002800C, ~0u },		// P3_OUTP_STATE (GPO_13, GPO_18 = USB_SW_SHDN)
	{ 0x40028010, ~0u },		// P2_DIR_STATE?
	{ 0x4002801C, ~0u },		// P2_INP_STATE?
	{ 0x40028028, ~0u }		// P_MUX_STATE?
	};

// Display engine (DUM): what Symbian does to it around sleep, display off and on. Under Linux
// it stops refreshing for good after STOP mode idle. Read every 100 ms only, so that Symbian
// can still reach its own deep sleep while the watch runs. PWR_CTRL is logged, not compared.
const TWatchReg KDumWatch[] =
	{
	{ 0x40004044, 0 },		// PWR_CTRL
	{ 0x40004090, ~0u },		// DUMCLKCTRL
	{ 0x4005C004, ~0u },		// PWM2_CTRL (backlight level)
	{ 0x4002800C, ~(1u << 17) },	// P3_OUTP_STATE (GPO_09/10 backlight; GPO_17 = modem RTS)
	{ 0x400BC000, ~0u },		// DUM main: CONF
	{ 0x400BC004, ~0u },		// CTRL
	{ 0x400BC008, ~0u },		// STAT
	{ 0x400BC00C, ~0u },		// DECODE
	{ 0x400BC010, ~0u },		// COM_BASE
	{ 0x400BC014, ~0u },		// SYNC_C
	{ 0x400BC018, ~0u },		// CLK_DIV
	{ 0x400BC01C, ~0u },
	{ 0x400BC020, ~0u },		// DIRTY_LOW
	{ 0x400BC024, ~0u },		// DIRTY_HIGH
	{ 0x400BC028, ~0u },		// FORMAT
	{ 0x400BC02C, ~0u },
	{ 0x400BC030, ~0u },		// WTCFG1
	{ 0x400BC034, ~0u },		// RTCFG1
	{ 0x400BC038, ~0u },		// WTCFG2
	{ 0x400BC03C, ~0u },		// RTCFG2
	{ 0x400BC040, ~0u },		// TCFG
	{ 0x400BC044, ~0u },		// OUTP_FORMAT1
	{ 0x400BC048, ~0u },		// OUTP_FORMAT2
	{ 0x400BC04C, ~0u },		// SYNC_MODE
	{ 0x400BC050, ~0u },		// SYNC_OUT_C
	{ 0x400BC054, ~0u },
	{ 0x400BC058, ~0u },
	{ 0x400BC05C, ~0u },
	{ 0x400B8000, ~0u },		// channel 0: MIN
	{ 0x400B8004, ~0u },		// MAX
	{ 0x400B8008, ~0u },		// CONF
	{ 0x400B800C, ~0u },		// STAT
	{ 0x400B8010, ~0u },		// CTRL
	{ 0x400B8100, ~0u },		// channel 1
	{ 0x400B8104, ~0u },
	{ 0x400B8108, ~0u },
	{ 0x400B810C, ~0u },
	{ 0x400B8110, ~0u },
	{ 0x400B8200, ~0u },		// channel 2
	{ 0x400B8204, ~0u },
	{ 0x400B8208, ~0u },
	{ 0x400B820C, ~0u },
	{ 0x400B8210, ~0u }
	};

const TWatch KWatches[] =
	{
	{ _S("D:\\other\\regwatch.txt"), _S("D:\\other\\reg_watch.txt"), KRegWatch,
	  sizeof(KRegWatch) / sizeof(KRegWatch[0]), 120, 2000, "plug USB in now" },
	{ _S("D:\\other\\dumwatch.txt"), _S("D:\\other\\dum_watch.txt"), KDumWatch,
	  sizeof(KDumWatch) / sizeof(KDumWatch[0]), 300, 100000,
	  "leave the phone until the display goes off, then wake it" }
	};
const TInt KNumWatches = sizeof(KWatches) / sizeof(KWatches[0]);

static void RegWatch(RRegProbe& aProbe, TLog& aLog, RFs& aFs, const TWatch& aWatch)
	{
	TPtrC file(aWatch.iFile);
	aLog.Line(_L8("== reg watch"));
	if (aWatch.iCount > KMaxWatchRegs)
		{
		aLog.Line(_L8("too many registers"));
		return;
		}
	RFile f;
	if (f.Replace(aFs, file, EFileWrite) != KErrNone)
		{
		aLog.Line(_L8("no file"));
		return;
		}
	TBuf8<16 + 9 * KMaxWatchRegs> line;
	line.Copy(_L8("ms"));
	for (TInt i = 0; i < aWatch.iCount; ++i)
		line.AppendFormat(_L8(" %08x"), aWatch.iRegs[i].iAddr);
	line.Append(_L8("\r\n"));
	f.Write(line);
	TUint32 last[KMaxWatchRegs];
	TUint32 cur[KMaxWatchRegs];
	Mem::FillZ(last, sizeof(last));
	TPtrC8 hint((const TUint8*)aWatch.iHint);
	aLog.Line(_L8("reg watch for %d s: %S"), aWatch.iSeconds, &hint);
	TTime start, now;
	start.UniversalTime();
	TInt rounds = 0, logged = 0;
	TInt64 us = 0;
	do
		{
		now.UniversalTime();
		us = now.MicroSecondsFrom(start).Int64();
		TBool changed = rounds == 0;
		for (TInt i = 0; i < aWatch.iCount; ++i)
			{
			if (aProbe.Peek(aWatch.iRegs[i].iAddr, cur[i]) != KErrNone)
				cur[i] = 0xdeadbeef;
			if ((cur[i] ^ last[i]) & aWatch.iRegs[i].iMask)
				changed = ETrue;
			}
		if (changed)
			{
			Mem::Copy(last, cur, aWatch.iCount * sizeof(TUint32));
			line.Format(_L8("%d"), (TInt)(us / 1000));
			for (TInt i = 0; i < aWatch.iCount; ++i)
				line.AppendFormat(_L8(" %08x"), cur[i]);
			line.Append(_L8("\r\n"));
			f.Write(line);
			++logged;
			}
		++rounds;
		User::After(aWatch.iPeriodUs);
		}
	while (us < (TInt64)aWatch.iSeconds * 1000000);
	f.Close();
	TBuf8<64> name;
	name.Copy(file);
	aLog.Line(_L8("%d changes in %d rounds in %S"), logged, rounds, &name);
	}

static void OpaScan(RRegProbe& aProbe, TLog& aLog, RFs& aFs)
	{
	aLog.Line(_L8("== opa scan"));
	TUint32 banks[16];
	if (OpaRamBanks(aProbe, banks) != KErrNone)
		{
		aLog.Line(_L8("no RAM bank list"));
		return;
		}
	TUint32* buf = new TUint32[KMaxRamWords];
	TOpaProxy* proxies = new TOpaProxy[KOpaMaxProxies];
	HBufC8* named = HBufC8::New(1024);
	if (!buf || !proxies || !named)
		{
		aLog.Line(_L8("no memory"));
		}
	else
		{
		TPtr8 namedPtr = named->Des();
		TInt found = OpaScanProxies(aProbe, aFs, banks, proxies, &namedPtr);
		// one log line per named proxy (the log adds its own line ends)
		while (namedPtr.Length() > 0)
			{
			TInt end = namedPtr.Find(_L8("\r\n"));
			if (end < 0)
				break;
			TPtrC8 line = namedPtr.Left(end);
			aLog.Line(_L8("%S"), &line);
			namedPtr.Delete(0, end + 2);
			}
		aLog.Line(_L8("%d proxies in D:\\other\\opa.txt"), found);
		if (found > 0)
			OpaRequestScan(aProbe, aLog, aFs, banks, buf, proxies, Min(found, KOpaMaxProxies));
		}
	delete named;
	delete[] proxies;
	delete[] buf;
	}

static TInt Run(RRegProbe& aProbe, TLog& aLog, RFs& aFs)
	{
	TEntry trigger;
	for (TInt i = 0; i < KNumWatches; ++i)
		if (aFs.Entry(TPtrC(KWatches[i].iTrigger), trigger) == KErrNone)
			{
			RegWatch(aProbe, aLog, aFs, KWatches[i]);
			aLog.Line(_L8("== done"));
			return KErrNone;
			}
	if (aFs.Entry(KFrameWatchTrigger, trigger) == KErrNone)
		{
		FrameWatch(aProbe, aLog, aFs);
		aLog.Line(_L8("== done"));
		return KErrNone;
		}
	if (aFs.Entry(KOpaWatchTrigger, trigger) == KErrNone)
		{
		OpaWatch(aProbe, aLog, aFs);
		aLog.Line(_L8("== done"));
		return KErrNone;
		}
	if (aFs.Entry(KOpaScanTrigger, trigger) == KErrNone)
		{
		OpaScan(aProbe, aLog, aFs);
		aLog.Line(_L8("== done"));
		return KErrNone;
		}
	if (aFs.Entry(KRamDumpTrigger, trigger) == KErrNone)
		{
		RamDump(aProbe, aLog, aFs);
		aLog.Line(_L8("== done"));
		return KErrNone;
		}
	if (aFs.Entry(KTraceTrigger, trigger) == KErrNone)
		{
		DspTrace(aProbe, aLog);
		// what the sound left: shared buffer (dspshared1-3.bin), last message per request
		// (dspchan<n>.bin)
		DspSnapshot(aProbe, aLog, aFs);
		DspChannelScan(aProbe, aLog, aFs);
		return KErrNone;
		}

	aLog.Line(_L8("== before"));
	Reg(aProbe, aLog, _L8("UART_CTRL"), KPhysUartCtrl);
	Reg(aProbe, aLog, _L8("UART_CLKMODE"), KPhysUartClkMode);
	Reg(aProbe, aLog, _L8("UART_LOOP"), KPhysUartLoop);
	Reg(aProbe, aLog, _L8("U3CLK"), KPhysU3Clk);
	Reg(aProbe, aLog, _L8("U4CLK"), KPhysU3Clk + 4);
	Reg(aProbe, aLog, _L8("U5CLK"), KPhysU5Clk);
	Reg(aProbe, aLog, _L8("U6CLK"), KPhysU3Clk + 12);
	Reg(aProbe, aLog, _L8("UARTCLK_CTRL"), KPhysUartClkCtrl);
	DumpUart(aProbe, aLog, _L8("UART3"), KPhysUart3);
	DumpUart(aProbe, aLog, _L8("UART4"), KPhysUart4);
	DumpUart(aProbe, aLog, _L8("UART5"), KPhysUart5);
	DumpUart(aProbe, aLog, _L8("UART6"), KPhysUart6);

	aLog.Line(_L8("== bring-up"));
	TUint32 v = 0;
	aProbe.Peek(KPhysUartClkCtrl, v);
	aProbe.Poke(KPhysUartClkCtrl, v | KUartClkCtrlU5);
	aProbe.Peek(KPhysUartClkMode, v);
	v = (v & ~(3u << KUart5ClkModeShift)) | (KClkModeOn << KUart5ClkModeShift);
	aProbe.Poke(KPhysUartClkMode, v);
	aProbe.Poke(KPhysU5Clk, KU5ClkX1Y1);
	aProbe.Poke(KPhysUart5 + KUartIerDlm, 0);                 // IER: no interrupts
	aProbe.Poke(KPhysUart5 + KUartLcr, KLcr8N1 | KLcrDlab);
	aProbe.Poke(KPhysUart5 + KUartRbrThrDll, KDivisor & 0xFF);
	aProbe.Poke(KPhysUart5 + KUartIerDlm, KDivisor >> 8);
	aProbe.Poke(KPhysUart5 + KUartLcr, KLcr8N1);
	aProbe.Poke(KPhysUart5 + KUartIirFcr, KFcrEnable);
	aLog.UartReady();   // from here on the log is mirrored to UART5, backlog first
	Reg(aProbe, aLog, _L8("UART_CLKMODE"), KPhysUartClkMode);
	Reg(aProbe, aLog, _L8("U5CLK"), KPhysU5Clk);
	Reg(aProbe, aLog, _L8("UARTCLK_CTRL"), KPhysUartClkCtrl);
	DumpUart(aProbe, aLog, _L8("UART5"), KPhysUart5);

	aLog.Line(_L8("== transmit"));
	TBuf8<64> msg;
	for (TInt i = 0; i < KRepeats; ++i)
		{
		msg.Format(_L8("UUUUUUUU P1i UART5 %d\r\n"), i);
		TInt r = aProbe.UartWrite(msg);
		if (i == 0 || r != msg.Length())
			aLog.Line(_L8("write %d -> %d"), i, r);
		if (r < 0)
			break;
		User::After(KGapUs);
		}
	DumpUart(aProbe, aLog, _L8("UART5"), KPhysUart5);

	aLog.Line(_L8("== clock block"));
	DumpBlock(aProbe, aLog, KPhysClkBase, 0x100 / 4);   // 256 bytes, aliased above that

	DspSnapshot(aProbe, aLog, aFs);
	DspChannelScan(aProbe, aLog, aFs);
	Survey(aProbe, aLog);
	RomDump(aProbe, aLog, aFs);
	aLog.Line(_L8("== done"));
	return KErrNone;
	}

static void MainL()
	{
	RFs fs;
	User::LeaveIfError(fs.Connect());
	CleanupClosePushL(fs);
	RFile file;
	User::LeaveIfError(file.Replace(fs, KLogFile, EFileWrite | EFileShareAny));
	CleanupClosePushL(file);
	RRegProbe probe;
	TLog log(file, probe);
	TBuf8<64> name;
	name.Copy(KLogFile);
	log.Line(_L8("log file: %S"), &name);

	TInt r = User::LoadLogicalDevice(KRegProbeLddFile);
	log.Line(_L8("LoadLogicalDevice: %d"), r);
	if (r != KErrNone && r != KErrAlreadyExists)
		User::Leave(r);
	r = probe.Open();
	log.Line(_L8("Open: %d"), r);
	User::LeaveIfError(r);
	CleanupClosePushL(probe);

	Run(probe, log, fs);

	CleanupStack::PopAndDestroy(3, &fs);   // probe, file, fs
	}

GLDEF_C TInt E32Main()
	{
	__UHEAP_MARK;
	CTrapCleanup* cleanup = CTrapCleanup::New();
	TRAPD(err, MainL());
	delete cleanup;
	__UHEAP_MARKEND;
	return err;
	}
