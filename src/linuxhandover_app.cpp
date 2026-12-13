// linuxhandover_app.cpp
// Test program for bare-metal handover LDD.
// Loads the payload (bare-metal stub + appended Linux zImage) from D:\other\p1i_linux.bin
// and hands over to it.

#include "linuxhandover.h"
#include "opascan.h"

#include <e32base.h>
#include <f32file.h>
#include <mdaaudiooutputstream.h>
#include <mdaaudioinputstream.h>
#include <mda/common/audio.h>
#include <mmf/common/mmffourcc.h>

_LIT(KPayloadFile, "D:\\other\\p1i_linux.bin");
_LIT(KLogFile, "C:\\linuxhandover.log");
// If this file exists, no audio stream is started: whatever plays keeps the DSP (e.g. the
// FM radio, whose audio path Linux cannot set up yet). Linux then has no PCM stream.
_LIT(KNoStreamFile, "D:\\other\\nostream.txt");
// Experimental: if this file exists, a raw microphone capture (8 kHz mono 16-bit, Symbian's
// audio input stream) is started too and left running, for working out how Linux reads it:
// the modem's analog loop to the codec's line input, the codec and the DSP's capture are
// then as Symbian sets them up.
_LIT(KMicStreamFile, "D:\\other\\micstream.txt");

// Firmware Linux needs from Symbian's ROM, which is not ours to distribute: copied to the
// card, where Linux's init puts other\firmware\ into /lib/firmware. The audio DSP images
// are in a data cage (AllFiles); the WLAN firmware is public.
static const struct { const TText* iSrc; const TText* iDst; } KFirmware[] = {
    { _S("Z:\\private\\10200B19\\DspStartupCode.bin"),
      _S("D:\\other\\firmware\\p1i-dsp\\DspStartupCode.bin") },
    { _S("Z:\\private\\10200B19\\DspStartupData.bin"),
      _S("D:\\other\\firmware\\p1i-dsp\\DspStartupData.bin") },
    { _S("Z:\\private\\10200B19\\DspCodecModule.bin"),
      _S("D:\\other\\firmware\\p1i-dsp\\DspCodecModule.bin") },
    { _S("Z:\\private\\10200B19\\DspSrcFilterCoefs.bin"),
      _S("D:\\other\\firmware\\p1i-dsp\\DspSrcFilterCoefs.bin") },
    { _S("Z:\\resource\\PhgSA2443_boot.bin"),
      _S("D:\\other\\firmware\\PhgSA2443_boot.bin") },
    { _S("Z:\\resource\\PhgSA2443_firmware.bin"),
      _S("D:\\other\\firmware\\PhgSA2443_firmware.bin") },
};

const TInt KMaxPayload = 4 * 1024 * 1024;

// RFs::FinaliseDrives() is exported by efsrv.dll (efsrv.dso has _ZN3RFs14FinaliseDrivesEv),
// but the UIQ 3.1 SDK's f32file.h does not declare it. A member function gets `this` as its
// first argument, so a free function bound to the same symbol is call-compatible. Needs
// DiskAdmin.
TInt RFsFinaliseDrives(RFs* aFs) __asm__("_ZN3RFs14FinaliseDrivesEv");

// Linux cannot start a PCM stream on the audio DSP yet: it accepts every message but never
// creates the stream. A stream Symbian started keeps running after the handover, though, and
// Linux can feed it (DSP area 0, 44.1 kHz 16-bit stereo, 2016-byte halves). So before the
// handover, play silence through Symbian's audio stream API until it runs, and hand over with
// the stream still open. Any failure here only means no sound under Linux.
// The microphone capture for micstream.txt: opened and read until it has delivered for
// KRunUs; then, with KQueued buffers queued, aOnRunning is called from the buffer callback,
// i.e. with the scheduler running (an input stream stalls once nothing takes its buffers,
// which is what happened when the handover followed after Start returned). aOnRunning does
// the handover; Start only returns if it fails, or the capture does.
class CMicStream : public CBase, public MMdaAudioInputStreamCallback {
public:
    static CMicStream* NewL() {
        CMicStream* self = new (ELeave) CMicStream;
        CleanupStack::PushL(self);
        self->iStream = CMdaAudioInputStream::NewL(*self);
        CleanupStack::Pop(self);
        return self;
    }
    TInt Start(TCallBack aOnRunning) {
        iOnRunning = aOnRunning;
        CPeriodic* timer = CPeriodic::New(CActive::EPriorityStandard);
        if (!timer)
            return KErrNoMemory;
        iSettings.iSampleRate = TMdaAudioDataSettings::ESampleRate8000Hz;
        iSettings.iChannels = TMdaAudioDataSettings::EChannelsMono;
        iSettings.iFlags = 0;
        iStream->Open(&iSettings);
        timer->Start(KTimeoutUs, KTimeoutUs, TCallBack(Timeout, this));
        CActiveScheduler::Start();
        delete timer;
        return iError;
    }
    TInt Copied() const { return iCopied; }
private:
    // 16 s queued, for the time the handover takes after the callback
    enum { KQueued = 64, KRunUs = 1500000, KTimeoutUs = 4000000 };
    static TInt Timeout(TAny* aSelf) {
        CMicStream* self = static_cast<CMicStream*>(aSelf);
        if (self->iStopping)
            return EFalse;   // the handover is under way
        if (self->iError == KErrNone)
            self->iError = KErrTimedOut;
        CActiveScheduler::Stop();
        return EFalse;
    }
    void Read(TInt aIndex) {
        iBuf[aIndex].Zero();
        TRAPD(r, iStream->ReadL(iBuf[aIndex]));
        if (r != KErrNone)
            iError = r;
    }
    void MaiscOpenComplete(TInt aError) {
        if (aError == KErrNone) {
            TRAP(aError, iStream->SetDataTypeL(TFourCC(KMMFFourCCCodePCM16)));
            if (aError == KErrNone)
                TRAP(aError, iStream->SetAudioPropertiesL(TMdaAudioDataSettings::ESampleRate8000Hz,
                                                          TMdaAudioDataSettings::EChannelsMono));
        }
        if (aError != KErrNone) {
            iError = aError;
            CActiveScheduler::Stop();
            return;
        }
        iStream->SetGain(iStream->MaxGain());
        Read(0);
        iStarted.UniversalTime();
    }
    void MaiscBufferCopied(TInt aError, const TDesC8& /*aBuffer*/) {
        if (aError != KErrNone || iStopping)
            return;
        ++iCopied;
        TTime now;
        now.UniversalTime();
        if (now.MicroSecondsFrom(iStarted).Int64() >= KRunUs) {
            iStopping = ETrue;
            for (TInt i = 0; i < KQueued; ++i)
                Read(i);
            iError = iOnRunning.CallBack();   // returns only if the handover failed
            CActiveScheduler::Stop();
            return;
        }
        Read(0);
    }
    void MaiscRecordComplete(TInt aError) {
        if (!iStopping) {
            iError = aError ? aError : KErrEof;
            CActiveScheduler::Stop();
        }
    }
    CMdaAudioInputStream* iStream;
    TMdaAudioDataSettings iSettings;
    TCallBack iOnRunning;
    TBuf8<4096> iBuf[KQueued];   // 256 ms each at 8 kHz mono
    TTime iStarted;
    TInt iCopied;
    TInt iError;
    TBool iStopping;
};

class CSilentStream : public CBase, public MMdaAudioOutputStreamCallback {
public:
    static CSilentStream* NewL() {
        CSilentStream* self = new (ELeave) CSilentStream;
        CleanupStack::PushL(self);
        self->iStream = CMdaAudioOutputStream::NewL(*self);
        self->iSilence.SetLength(self->iSilence.MaxLength());
        self->iSilence.FillZ();
        CleanupStack::Pop(self);
        return self;
    }
    // Opens the stream and keeps silence queued; returns once it has played for KRunUs, or
    // after KTimeoutUs. The stream stays open (deleting it would stop the DSP stream).
    TInt Start() {
        CPeriodic* timer = CPeriodic::New(CActive::EPriorityStandard);
        if (!timer)
            return KErrNoMemory;
        iSettings.iSampleRate = TMdaAudioDataSettings::ESampleRate44100Hz;
        iSettings.iChannels = TMdaAudioDataSettings::EChannelsStereo;
        iSettings.iFlags = TMdaAudioDataSettings::ENoNetworkRouting;
        iSettings.iVolume = 0;
        iStream->Open(&iSettings);
        timer->Start(KTimeoutUs, KTimeoutUs, TCallBack(Timeout, this));
        CActiveScheduler::Start();
        delete timer;
        // Nothing refills the queue from here on (no scheduler running): queue ~2 s more,
        // so the stream does not run dry (and stop) before the handover.
        if (iError == KErrNone)
            for (TInt i = 0; i < KTail; ++i)
                Write();
        return iError;
    }
    TInt Copied() const { return iCopied; }
private:
    enum { KQueued = 10, KTail = 90, KRunUs = 1500000, KTimeoutUs = 4000000 };
    static TInt Timeout(TAny* aSelf) {
        CSilentStream* self = static_cast<CSilentStream*>(aSelf);
        if (self->iError == KErrNone && self->iCopied == 0)
            self->iError = KErrTimedOut;
        CActiveScheduler::Stop();
        return EFalse;
    }
    void Write() {
        TRAPD(r, iStream->WriteL(iSilence));
        if (r != KErrNone)
            iError = r;
    }
    void MaoscOpenComplete(TInt aError) {
        if (aError != KErrNone) {
            iError = aError;
            CActiveScheduler::Stop();
            return;
        }
        TRAPD(r, iStream->SetAudioPropertiesL(TMdaAudioDataSettings::ESampleRate44100Hz,
                                              TMdaAudioDataSettings::EChannelsStereo));
        if (r != KErrNone) {
            iError = r;
            CActiveScheduler::Stop();
            return;
        }
        iStream->SetVolume(iStream->MaxVolume());
        for (TInt i = 0; i < KQueued; ++i)
            Write();
        iStarted.UniversalTime();
    }
    void MaoscBufferCopied(TInt aError, const TDesC8& /*aBuffer*/) {
        if (aError != KErrNone)
            return;   // KErrAbort when the stream stops
        ++iCopied;
        Write();      // keep KQueued buffers queued
        TTime now;
        now.UniversalTime();
        if (now.MicroSecondsFrom(iStarted).Int64() >= KRunUs && !iStopping) {
            iStopping = ETrue;
            CActiveScheduler::Stop();
        }
    }
    void MaoscPlayComplete(TInt aError) {
        if (!iStopping) {
            iError = aError ? aError : KErrEof;
            CActiveScheduler::Stop();
        }
    }
    CMdaAudioOutputStream* iStream;
    TMdaAudioDataSettings iSettings;
    TBuf8<4096> iSilence;   // 23 ms at 44.1 kHz stereo
    TTime iStarted;
    TInt iCopied;
    TInt iError;
    TBool iStopping;
};

// Copies aSrc to aDst unless aDst exists with the same size. Returns 1 when copied, 0 when
// already there, or an error.
static TInt CopyFirmware(RFs& aFs, const TDesC& aSrc, const TDesC& aDst) {
    RFile src;
    TInt r = src.Open(aFs, aSrc, EFileRead | EFileShareReadersOnly);
    if (r != KErrNone)
        return r;
    TInt size = 0;
    r = src.Size(size);
    TEntry entry;
    if (r == KErrNone && aFs.Entry(aDst, entry) == KErrNone && entry.iSize == size) {
        src.Close();
        return 0;
    }
    HBufC8* buf = NULL;
    if (r == KErrNone && (buf = HBufC8::New(size)) == NULL)
        r = KErrNoMemory;
    if (r == KErrNone) {
        TPtr8 ptr = buf->Des();
        r = src.Read(ptr, size);
    }
    src.Close();
    if (r == KErrNone) {
        aFs.MkDirAll(aDst);   // KErrAlreadyExists when it is there
        RFile dst;
        r = dst.Replace(aFs, aDst, EFileWrite);
        if (r == KErrNone) {
            r = dst.Write(*buf);
            if (r == KErrNone)
                r = dst.Flush();
            dst.Close();
            if (r != KErrNone)
                aFs.Delete(aDst);   // a partial copy would be taken as up to date
        }
    }
    delete buf;
    return r == KErrNone ? 1 : r;
}

// Everything the handover needs at the end of MainL, for FinaliseAndHandover
struct TFinal {
    RFs* iFs;
    RFile* iPayloadFile;
    RFile* iLogFile;
    RLinuxHandover* iHandover;
    HBufC8* iPayload;
};
static TFinal gFinal;

// Linux takes over without Symbian shutting down, which for the file systems is like
// pulling the battery. Close our files and finalise every drive (D:, which the payload came
// from, included) so no FAT is left dirty. Finalise, log the result, then finalise again,
// because writing the log dirties C: once more. Then the handover to the bare-metal payload
// at physical 0x80600000, which does not return; if it does, the error is logged.
static TInt FinaliseAndHandover(TAny* /*aUnused*/) {
    TFinal& f = gFinal;
    TBuf8<160> logBuf;
    f.iPayloadFile->Close();
    TInt r = RFsFinaliseDrives(f.iFs);
    logBuf.Format(_L8("FinaliseDrives: %d\r\nInitiating handover...\r\n"), r);
    f.iLogFile->Write(logBuf);
    f.iLogFile->Flush();
    f.iLogFile->Close();
    RFsFinaliseDrives(f.iFs);

    r = f.iHandover->Handover(*f.iPayload, 0x80600000);

    if (f.iLogFile->Open(*f.iFs, KLogFile, EFileWrite | EFileShareAny) == KErrNone) {
        TInt pos = 0;
        f.iLogFile->Seek(ESeekEnd, pos);
        logBuf.Format(_L8("Handover returned (error): %d\r\n"), r);
        f.iLogFile->Write(logBuf);
        f.iLogFile->Flush();
    }
    return r;
}

static void MainL() {
    RFs fs;
    User::LeaveIfError(fs.Connect());
    CleanupClosePushL(fs);

    RFile logFile;
    User::LeaveIfError(logFile.Replace(fs, KLogFile, EFileWrite | EFileShareAny));
    CleanupClosePushL(logFile);

    TBuf8<256> logBuf;

    logBuf.Copy(_L8("linuxhandover_app starting\r\n"));
    logFile.Write(logBuf);
    logFile.Flush();

    // Load the LDD.
    TInt r = User::LoadLogicalDevice(KLinuxHandoverLddFile);
    logBuf.Format(_L8("LoadLogicalDevice: %d\r\n"), r);
    logFile.Write(logBuf);
    logFile.Flush();
    if (r != KErrNone && r != KErrAlreadyExists)
        User::Leave(r);

    // Open the channel.
    RLinuxHandover handover;
    r = handover.Open();
    logBuf.Format(_L8("Open: %d\r\n"), r);
    logFile.Write(logBuf);
    logFile.Flush();
    User::LeaveIfError(r);
    CleanupClosePushL(handover);

    // Snapshot the MMU state and log it BEFORE attempting the handover, so the data
    // survives even if the handover aborts the thread (KERN-EXEC 3).
    TMmuInfo mmu;
    r = handover.MmuInfo(mmu);
    logBuf.Format(_L8("MmuInfo: %d\r\n"), r);
    logFile.Write(logBuf);
    if (r == KErrNone) {
        logBuf.Format(_L8("  Control  %08x\r\n  TTBR     %08x\r\n  DACR     %08x\r\n"),
                      mmu.iControl, mmu.iTtbr, mmu.iDacr);
        logFile.Write(logBuf);
        logBuf.Format(_L8("  FCSE PID %08x\r\n  payload  phys %08x sectionVA %08x\r\n"),
                      mmu.iFcsePid, mmu.iPayloadPhys, mmu.iSectionVA);
        logFile.Write(logBuf);
        logBuf.Format(_L8("  target L1 @%08x = %08x\r\n"), mmu.iDescPhys, mmu.iDescCurrent);
        logFile.Write(logBuf);
        logBuf.Format(_L8("  self VA  %08x  L1 @%08x = %08x\r\n"), mmu.iSelfVA,
                      mmu.iSelfDescPhys, mmu.iSelfDesc);
        logFile.Write(logBuf);
    }
    logFile.Flush();

    // Copy the firmware to the card (only what is missing or changed), before the payload
    // takes up the heap. A failure only costs Linux that firmware.
    for (TUint i = 0; i < sizeof(KFirmware) / sizeof(KFirmware[0]); ++i) {
        TPtrC dst(KFirmware[i].iDst);
        r = CopyFirmware(fs, TPtrC(KFirmware[i].iSrc), dst);
        TBuf8<64> name;
        name.Copy(TParsePtrC(dst).NameAndExt());
        logBuf.Format(_L8("Firmware %S: %d (1 copied, 0 present)\r\n"), &name, r);
        logFile.Write(logBuf);
    }
    logFile.Flush();

    // Read the bare-metal binary.
    RFile payloadFile;
    r = payloadFile.Open(fs, KPayloadFile, EFileRead);
    logBuf.Format(_L8("Open payload: %d\r\n"), r);
    logFile.Write(logBuf);
    logFile.Flush();
    User::LeaveIfError(r);
    CleanupClosePushL(payloadFile);

    TInt payloadSize = 0;
    User::LeaveIfError(payloadFile.Size(payloadSize));
    if (payloadSize <= 0 || payloadSize > KMaxPayload)
        User::Leave(KErrTooBig);

    logBuf.Format(_L8("Payload size: %d bytes\r\n"), payloadSize);
    logFile.Write(logBuf);
    logFile.Flush();

    HBufC8* payloadBuf = HBufC8::NewLC(payloadSize);
    TPtr8 payloadPtr = payloadBuf->Des();
    User::LeaveIfError(payloadFile.Read(payloadPtr, payloadSize));

    // The modem's OPA objects for Linux (vibrator, LEDs, battery record): their session and
    // stub addresses are only valid for this Symbian boot, so scan for them now, through
    // regprobe.ldd, into D:\other\opa.txt. A failure only costs those features in Linux.
    {
        RRegProbe probe;
        TUint32 banks[16];
        r = User::LoadLogicalDevice(KRegProbeLddFile);
        if (r == KErrNone || r == KErrAlreadyExists)
            r = probe.Open();
        if (r == KErrNone) {
            r = OpaRamBanks(probe, banks);
            if (r == KErrNone)
                r = OpaScanProxies(probe, fs, banks, NULL, NULL);
            probe.Close();
        }
        logBuf.Format(_L8("OPA scan: %d (proxies, or error)\r\n"), r);
        logFile.Write(logBuf);
        logFile.Flush();
    }

    TEntry noStream;
    if (fs.Entry(KNoStreamFile, noStream) == KErrNone) {
        logBuf.Copy(_L8("Read complete. nostream.txt: no audio stream. Finalising drives...\r\n"));
    } else {
        logBuf.Copy(_L8("Read complete. Starting the audio stream...\r\n"));
        logFile.Write(logBuf);
        logFile.Flush();

        // Never deleted: the stream has to be running at the handover.
        CActiveScheduler* scheduler = new (ELeave) CActiveScheduler;
        CActiveScheduler::Install(scheduler);
        CSilentStream* stream = NULL;
        TRAP(r, stream = CSilentStream::NewL());
        if (r == KErrNone)
            r = stream->Start();
        logBuf.Format(_L8("Audio stream: %d, %d buffers played. Finalising drives...\r\n"), r,
                      stream ? stream->Copied() : 0);
    }
    logFile.Write(logBuf);
    logFile.Flush();

    gFinal.iFs = &fs;
    gFinal.iPayloadFile = &payloadFile;
    gFinal.iLogFile = &logFile;
    gFinal.iHandover = &handover;
    gFinal.iPayload = payloadBuf;

    TEntry micStream;
    if (fs.Entry(KMicStreamFile, micStream) == KErrNone) {
        if (!CActiveScheduler::Current()) {
            CActiveScheduler* micScheduler = new (ELeave) CActiveScheduler;
            CActiveScheduler::Install(micScheduler);
        }
        logBuf.Copy(_L8("micstream.txt: starting the microphone capture, handover from its"
                        " callback\r\n"));
        logFile.Write(logBuf);
        logFile.Flush();
        // on the card too, where Linux can read it (rewritten below if the handover fails)
        RFile micLog;
        if (micLog.Replace(fs, _L("D:\\other\\micstream.log"), EFileWrite) == KErrNone) {
            micLog.Write(logBuf);
            micLog.Close();
        }
        // Never deleted either: the capture has to be running at the handover.
        CMicStream* mic = NULL;
        TRAP(r, mic = CMicStream::NewL());
        if (r == KErrNone)
            r = mic->Start(TCallBack(FinaliseAndHandover));
        // only here if the capture or the handover failed
        if (logFile.Open(fs, KLogFile, EFileWrite | EFileShareAny) == KErrNone ||
            logFile.SubSessionHandle()) {
            TInt pos = 0;
            logFile.Seek(ESeekEnd, pos);
        }
        logBuf.Format(_L8("micstream.txt: microphone capture %d, %d buffers\r\n"), r,
                      mic ? mic->Copied() : 0);
        logFile.Write(logBuf);
        logFile.Flush();
        if (micLog.Replace(fs, _L("D:\\other\\micstream.log"), EFileWrite) == KErrNone) {
            micLog.Write(logBuf);
            micLog.Close();
        }
    }

    FinaliseAndHandover(NULL);

    CleanupStack::PopAndDestroy(5, &fs);  // payloadBuf, payloadFile, handover, logFile, fs
}

GLDEF_C TInt E32Main() {
    __UHEAP_MARK;
    CTrapCleanup* cleanup = CTrapCleanup::New();
    TRAPD(err, MainL());
    delete cleanup;
    __UHEAP_MARKEND;
    return err;
}
