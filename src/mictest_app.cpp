// mictest -- record 10 s from the microphone as raw PCM through Symbian's audio input stream
// (CMdaAudioInputStream: 16-bit little-endian, mono, 8 kHz), for the voice path in Linux:
// run regprobe with D:\other\dsptrace.txt first, then this, and the trace shows how the
// DSP is set up for raw capture (the voice recorder only records AMR, encoded by the DSP).
//
// Output in D:\other\: mic.raw (the samples) and mictest.log (each step and its result).
// No UI; start it from a file manager (X-plore), like regprobe.

#include <e32base.h>
#include <f32file.h>
#include <mdaaudioinputstream.h>
#include <mda/common/audio.h>
#include <mmf/common/mmffourcc.h>

_LIT(KRawFile, "D:\\other\\mic.raw");
_LIT(KLogFile, "D:\\other\\mictest.log");
const TInt KRate = 8000;
const TInt KSeconds = 10;
const TInt KBytes = KRate * 2 * KSeconds;
const TInt KBufBytes = 4096;
const TInt KTimeoutSeconds = KSeconds + 10;	// no callbacks: give up

class CMicTest : public CBase, public MMdaAudioInputStreamCallback
	{
public:
	static CMicTest* NewLC(RFs& aFs);
	~CMicTest();
	void Start();
	TInt iResult;

private:
	CMicTest(RFs& aFs) : iFs(aFs), iBufPtr(NULL, 0) {}
	void ConstructL();
	void Log(TRefByValue<const TDesC8> aFmt, ...);
	void ReadNext();
	void Done(TInt aResult);
	static TInt Timeout(TAny* aSelf);
	// MMdaAudioInputStreamCallback
	void MaiscOpenComplete(TInt aError);
	void MaiscBufferCopied(TInt aError, const TDesC8& aBuffer);
	void MaiscRecordComplete(TInt aError);

	RFs& iFs;
	RFile iRaw, iLog;
	CMdaAudioInputStream* iStream;
	TMdaAudioDataSettings iSettings;
	HBufC8* iBuf;
	TPtr8 iBufPtr;
	TInt iTotal, iBuffers;
	TBool iStopping;
	CPeriodic* iTimer;
	TTime iStart;
	};

CMicTest* CMicTest::NewLC(RFs& aFs)
	{
	CMicTest* self = new (ELeave) CMicTest(aFs);
	CleanupStack::PushL(self);
	self->ConstructL();
	return self;
	}

void CMicTest::ConstructL()
	{
	User::LeaveIfError(iLog.Replace(iFs, KLogFile, EFileWrite | EFileShareAny));
	User::LeaveIfError(iRaw.Replace(iFs, KRawFile, EFileWrite));
	iBuf = HBufC8::NewL(KBufBytes);
	iBufPtr.Set(iBuf->Des());
	iTimer = CPeriodic::NewL(CActive::EPriorityStandard);
	iStream = CMdaAudioInputStream::NewL(*this, EMdaPriorityMax, EMdaPriorityPreferenceTimeAndQuality);
	}

CMicTest::~CMicTest()
	{
	delete iStream;
	delete iTimer;
	delete iBuf;
	iRaw.Close();
	iLog.Close();
	}

void CMicTest::Log(TRefByValue<const TDesC8> aFmt, ...)
	{
	VA_LIST list;
	VA_START(list, aFmt);
	TBuf8<160> line;
	TTime now;
	now.UniversalTime();
	line.Format(_L8("%6d ms "), (TInt)(now.MicroSecondsFrom(iStart).Int64() / 1000));
	line.AppendFormatList(aFmt, list);
	line.Append(_L8("\r\n"));
	iLog.Write(line);
	iLog.Flush();
	VA_END(list);
	}

void CMicTest::Start()
	{
	iStart.UniversalTime();
	Log(_L8("mictest: %d s at %d Hz, 16-bit mono"), KSeconds, KRate);
	iSettings.iSampleRate = TMdaAudioDataSettings::ESampleRate8000Hz;
	iSettings.iChannels = TMdaAudioDataSettings::EChannelsMono;
	iSettings.iFlags = 0;
	iStream->Open(&iSettings);
	iTimer->Start(KTimeoutSeconds * 1000000, KTimeoutSeconds * 1000000, TCallBack(Timeout, this));
	}

TInt CMicTest::Timeout(TAny* aSelf)
	{
	CMicTest* self = static_cast<CMicTest*>(aSelf);
	self->Log(_L8("timeout: %d bytes in %d buffers"), self->iTotal, self->iBuffers);
	self->Done(KErrTimedOut);
	return 0;
	}

void CMicTest::MaiscOpenComplete(TInt aError)
	{
	Log(_L8("open: %d"), aError);
	if (aError != KErrNone)
		{
		Done(aError);
		return;
		}
	TRAPD(err, iStream->SetDataTypeL(TFourCC(KMMFFourCCCodePCM16)));
	Log(_L8("data type PCM16: %d, now %08x"), err, iStream->DataType().FourCC());
	TRAP(err, iStream->SetAudioPropertiesL(TMdaAudioDataSettings::ESampleRate8000Hz,
	                                       TMdaAudioDataSettings::EChannelsMono));
	Log(_L8("8 kHz mono: %d"), err);
	Log(_L8("gain %d of %d: setting the maximum"), iStream->Gain(), iStream->MaxGain());
	iStream->SetGain(iStream->MaxGain());
	ReadNext();
	}

void CMicTest::ReadNext()
	{
	iBufPtr.Zero();
	TRAPD(err, iStream->ReadL(iBufPtr));
	if (err != KErrNone)
		{
		Log(_L8("read: %d"), err);
		Done(err);
		}
	}

void CMicTest::MaiscBufferCopied(TInt aError, const TDesC8& aBuffer)
	{
	if (aError != KErrNone)
		{
		Log(_L8("buffer: %d (%d bytes in %d buffers)"), aError, iTotal, iBuffers);
		if (!iStopping)
			Done(aError);
		return;
		}
	if (iBuffers == 0)
		Log(_L8("first buffer: %d bytes"), aBuffer.Length());
	iRaw.Write(aBuffer);
	iTotal += aBuffer.Length();
	++iBuffers;
	if (iTotal >= KBytes && !iStopping)
		{
		Log(_L8("%d bytes in %d buffers: stopping"), iTotal, iBuffers);
		iStopping = ETrue;
		iStream->Stop();
		return;
		}
	if (!iStopping)
		ReadNext();
	}

void CMicTest::MaiscRecordComplete(TInt aError)
	{
	Log(_L8("record complete: %d (%d bytes)"), aError, iTotal);
	Done(iTotal >= KBytes ? KErrNone : aError);
	}

void CMicTest::Done(TInt aResult)
	{
	iTimer->Cancel();
	iResult = aResult;
	Log(_L8("done: %d"), aResult);
	iRaw.Flush();
	CActiveScheduler::Stop();
	}

static void RunL()
	{
	RFs fs;
	User::LeaveIfError(fs.Connect());
	CleanupClosePushL(fs);
	CMicTest* test = CMicTest::NewLC(fs);
	test->Start();
	CActiveScheduler::Start();
	CleanupStack::PopAndDestroy(2, &fs);
	}

GLDEF_C TInt E32Main()
	{
	__UHEAP_MARK;
	CTrapCleanup* cleanup = CTrapCleanup::New();
	CActiveScheduler* scheduler = new CActiveScheduler;
	TInt err = KErrNoMemory;
	if (cleanup && scheduler)
		{
		CActiveScheduler::Install(scheduler);
		TRAP(err, RunL());
		}
	delete scheduler;
	delete cleanup;
	__UHEAP_MARKEND;
	return err;
	}
