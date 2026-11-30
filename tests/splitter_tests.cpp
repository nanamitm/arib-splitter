// Run the production input callbacks with deterministic IAsyncReader data.
#include "stdafx.h"
#include <initguid.h>
#include <qnetwork.h>
#include "LAVSplitter.h"
#include "InputPin.h"
#include "OutputPin.h"
#include "PacketAllocator.h"
#include "moreuuids.h"
#include "IGraphRebuildDelegate.h"
#include "IMediaSideDataFFmpeg.h"
#include "ILAVDynamicAllocator.h"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <thread>
#include <climits>

CFactoryTemplate g_Templates[1] = {};
int g_cTemplates = 0;

static void check(bool ok, const char *message)
{
    if (!ok)
        throw std::runtime_error(message);
}

struct Reader : IAsyncReader
{
    const std::vector<BYTE> data{0x47, 1, 2, 3, 4, 5, 6};
    bool reliableLength = true;
    LONGLONG availableOverride = -1;
    std::atomic<bool> blockNextRead{false}, flushing{false};
    std::atomic<int> flushBegins{0}, flushEnds{0};
    CAMEvent readEntered{TRUE}, releaseRead{TRUE};
    std::vector<LONGLONG> singleByteReads;

    STDMETHODIMP QueryInterface(REFIID iid, void **object) override
    {
        if (!object)
            return E_POINTER;
        *object = nullptr;
        if (iid != IID_IUnknown && iid != IID_IAsyncReader)
            return E_NOINTERFACE;
        *object = static_cast<IAsyncReader *>(this);
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return 1; }
    STDMETHODIMP_(ULONG) Release() override { return 1; }
    STDMETHODIMP RequestAllocator(IMemAllocator *, ALLOCATOR_PROPERTIES *, IMemAllocator **) override
    {
        return E_NOTIMPL;
    }
    STDMETHODIMP Request(IMediaSample *, DWORD_PTR) override { return E_NOTIMPL; }
    STDMETHODIMP WaitForNext(DWORD, IMediaSample **, DWORD_PTR *) override { return E_NOTIMPL; }
    STDMETHODIMP SyncReadAligned(IMediaSample *) override { return E_NOTIMPL; }
    STDMETHODIMP SyncRead(LONGLONG pos, LONG size, BYTE *buffer) override
    {
        if (flushing)
            return VFW_E_WRONG_STATE;
        if (blockNextRead.exchange(false))
        {
            readEntered.Set();
            if (!releaseRead.Wait(5000))
                return VFW_E_TIMEOUT;
            if (flushing)
                return VFW_E_WRONG_STATE;
        }
        if (size == 1)
            singleByteReads.push_back(pos);
        if (pos < 0 || size < 0)
            return E_INVALIDARG;
        if (pos >= static_cast<LONGLONG>(data.size()))
            return S_FALSE;
        const size_t count = (std::min)(static_cast<size_t>(size), data.size() - static_cast<size_t>(pos));
        memcpy(buffer, data.data() + pos, count);
        return count == static_cast<size_t>(size) ? S_OK : S_FALSE;
    }
    STDMETHODIMP Length(LONGLONG *total, LONGLONG *available) override
    {
        if (!reliableLength)
            return E_NOTIMPL;
        *total = data.size();
        *available = availableOverride < 0 ? data.size() : availableOverride;
        return S_OK;
    }
    STDMETHODIMP BeginFlush() override
    {
        ++flushBegins;
        flushing = true;
        releaseRead.Set();
        return S_OK;
    }
    STDMETHODIMP EndFlush() override
    {
        ++flushEnds;
        flushing = false;
        return S_OK;
    }
};

struct InputPinTest : CLAVInputPin
{
    InputPinTest(CLAVSplitter *filter, Reader *reader, HRESULT *hr)
        : CLAVInputPin(NAME("test input"), filter, filter, hr)
    {
        m_pAsyncReader = reader;
    }
    ~InputPinTest() { m_pAsyncReader = nullptr; m_pStreamControl = nullptr; }
    int read(BYTE *buffer, int size) { return Read(this, buffer, size); }
    int64_t seek(int64_t offset, int whence) { return Seek(this, offset, whence); }
    LONGLONG position() const { return m_llPos; }
    void control(IStreamSourceControl *control) { m_pStreamControl = control; }
    void urlSource(bool url) { m_bURLSource = url; }
};

static void inputTests(CLAVSplitter &filter)
{
    HRESULT hr = S_OK;
    Reader reader;
    InputPinTest pin(&filter, &reader, &hr);
    check(SUCCEEDED(hr), "construct input pin");
    BYTE buffer[16] = {};
    check(pin.seek(0, SEEK_SET) == 0, "seek to start");
    check(pin.read(buffer, 3) == 3 && memcmp(buffer, reader.data.data(), 3) == 0, "complete read");
    check(pin.read(buffer, sizeof(buffer)) == 4 && memcmp(buffer, reader.data.data() + 3, 4) == 0,
          "partial read with reliable length");
    check(pin.read(buffer, sizeof(buffer)) == AVERROR_EOF, "EOF after reliable partial read");

    check(pin.seek(2, SEEK_SET) == 2, "seek for fallback");
    reader.reliableLength = false;
    check(pin.read(buffer, sizeof(buffer)) == 5 && memcmp(buffer, reader.data.data() + 2, 5) == 0,
          "fallback reads consecutive bytes rather than repeating one");
    check(reader.singleByteReads == std::vector<LONGLONG>({2, 3, 4, 5, 6, 7}), "fallback checks EOF once");
    check(pin.position() == 7, "fallback advances by actual bytes");
    check(pin.read(buffer, sizeof(buffer)) == AVERROR_EOF, "fallback EOF");

    reader.reliableLength = true;
    check(pin.seek(-3, SEEK_END) == 4, "negative end offset seeks before EOF");
    check(pin.read(buffer, 3) == 3 && memcmp(buffer, reader.data.data() + 4, 3) == 0, "read actual tail bytes");
    check(pin.seek(0, SEEK_END) == 7, "zero end offset seeks to EOF");
    check(pin.seek(3, SEEK_END) == 10, "positive end offset preserves the requested position");
    check(pin.seek(-100, SEEK_END) < 0 && pin.position() == 10, "invalid end offset preserves old position");
    check(pin.seek(0, SEEK_SET) == 0, "return to start");
    check(pin.seek(2, SEEK_CUR) == 2, "relative seek still works");
    check(pin.seek(0, AVSEEK_SIZE) == 7 && pin.position() == 2, "size query preserves position");
    check(pin.seek(LLONG_MAX, SEEK_SET) == LLONG_MAX, "large absolute offset is preserved");
    check(pin.seek(1, SEEK_CUR) < 0 && pin.position() == LLONG_MAX, "relative overflow preserves position");
    check(pin.seek(LLONG_MIN, SEEK_END) < 0 && pin.position() == LLONG_MAX, "negative end target is rejected");
    reader.reliableLength = false;
    check(pin.seek(0, AVSEEK_SIZE) < 0 && pin.seek(0, SEEK_END) < 0 && pin.position() == LLONG_MAX,
          "unknown length cannot fabricate a size or end-relative position");
    puts("PASS: input complete/partial reads, unreliable length, EOF, signed tail seeks");
}

struct StreamControl : IStreamSourceControl
{
    HRESULT result = S_OK;
    STDMETHODIMP QueryInterface(REFIID, void **) override { return E_NOINTERFACE; }
    STDMETHODIMP_(ULONG) AddRef() override { return 1; }
    STDMETHODIMP_(ULONG) Release() override { return 1; }
    STDMETHODIMP GetStreamDuration(REFERENCE_TIME *time) override { *time = 10000000; return S_OK; }
    STDMETHODIMP SeekStream(REFERENCE_TIME) override { return result; }
};

static void inputSeekTests(CLAVSplitter &filter)
{
    {
        HRESULT hr = S_OK;
        Reader reader;
        StreamControl control;
        InputPinTest pin(&filter, &reader, &hr);
        pin.control(&control);
        BYTE buffer[3];
        check(pin.read(buffer, 3) == 3 && pin.SeekStream(10000000) == S_OK,
              "time seek succeeds before AVIO has been allocated");
        check(pin.position() == 0 && pin.read(buffer, 3) == 3 && memcmp(buffer, reader.data.data(), 3) == 0,
              "time seek also resets a reader without an AVIO context");
    }
    for (bool atEOF : {false, true})
    {
        HRESULT hr = S_OK;
        Reader reader;
        StreamControl control;
        InputPinTest pin(&filter, &reader, &hr);
        pin.control(&control);
        AVIOContext *pb = nullptr;
        check(pin.GetAVIOContext(&pb) == S_OK, "create input AVIO");
        BYTE buffer[16] = {};
        check(avio_read(pb, buffer, 3) == 3, "read old input through AVIO");
        if (atEOF)
        {
            avio_read(pb, buffer, sizeof(buffer));
            avio_read(pb, buffer, sizeof(buffer));
            check(pb->eof_reached, "old input reached EOF");
            pb->error = AVERROR(EIO);
        }
        check(pin.SeekStream(10000000) == S_OK, "upstream time seek succeeds");
        check(pin.position() == 0 && avio_tell(pb) == 0 && !pb->eof_reached && !pb->error,
              "time seek resets input position and AVIO EOF/error together");
        AVFormatContext *ctx = avformat_alloc_context();
        check(ctx != nullptr, "create byte-seek context");
        ctx->pb = pb;
        ctx->iformat = av_find_input_format("mpegts");
        const int result = av_seek_frame(ctx, -1, 0, AVSEEK_FLAG_BYTE);
        avformat_free_context(ctx);
        check(result >= 0, "demuxer resets to byte zero after upstream time seek");
        check(avio_read(pb, buffer, 3) == 3 && memcmp(buffer, reader.data.data(), 3) == 0,
              "first bytes after upstream time seek come from the new input head");
    }
    for (HRESULT result : {E_FAIL, S_FALSE})
    {
        HRESULT hr = S_OK;
        Reader reader;
        StreamControl control;
        control.result = result;
        InputPinTest pin(&filter, &reader, &hr);
        pin.control(&control);
        AVIOContext *pb = nullptr;
        check(pin.GetAVIOContext(&pb) == S_OK, "create unchanged input AVIO");
        BYTE buffer[3];
        check(avio_read(pb, buffer, 3) == 3, "buffer old input before unsuccessful seek");
        const LONGLONG position = pin.position();
        check(pin.SeekStream(10000000) == result && pin.position() == position && avio_tell(pb) == 3,
              "unsuccessful upstream seek preserves input position");
        check(avio_read(pb, buffer, 2) == 2 && memcmp(buffer, reader.data.data() + 3, 2) == 0,
              "unsuccessful upstream seek preserves buffered input");
    }
    {
        HRESULT hr = S_OK;
        Reader reader;
        InputPinTest pin(&filter, &reader, &hr);
        AVIOContext *pb = nullptr;
        check(pin.GetAVIOContext(&pb) == S_OK, "create progressive input AVIO");
        reader.availableOverride = 3;
        pb->direct = 1;
        check(avio_seek(pb, 6, SEEK_SET) == 6 && avio_tell(pb) == 6 && pin.position() == 6,
              "seek beyond downloaded prefix preserves the exact target in both layers");
        reader.availableOverride = reader.data.size(); // Download completes before reading.
        BYTE byte = 0;
        check(avio_read(pb, &byte, 1) == 1 && byte == reader.data[6], "read the requested byte after download");
    }
    {
        // Opening a download still in progress must not wait for its tail, which
        // FFmpeg only reads to estimate the duration. After opening, and for other
        // sources, seeks keep the exact position.
        HRESULT hr = S_OK;
        Reader reader;
        InputPinTest pin(&filter, &reader, &hr);
        reader.availableOverride = 3;
        pin.SetOpening(true);
        check(pin.seek(6, SEEK_SET) == 6 && pin.position() == 6,
              "non-URL input keeps the exact position while opening");
        pin.urlSource(true);
        check(pin.seek(2, SEEK_SET) == 2 && pin.position() == 2,
              "URL input seeks exactly within the downloaded prefix while opening");
        check(pin.seek(6, SEEK_SET) == 3 && pin.position() == 3,
              "URL input reads the download edge instead of waiting for the tail while opening");
        reader.availableOverride = -1; // Download complete.
        check(pin.seek(6, SEEK_SET) == 6 && pin.position() == 6,
              "completed URL download seeks exactly while opening");
        reader.availableOverride = 3;
        pin.SetOpening(false);
        check(pin.seek(6, SEEK_SET) == 6 && pin.position() == 6,
              "URL input keeps the exact position after opening");
        pin.urlSource(false);
    }
    {
        // A read canceled by a flush must not leave a sticky AVIO error behind,
        // or the real end of the input is reported as that error instead of EOF.
        HRESULT hr = S_OK;
        Reader reader;
        InputPinTest pin(&filter, &reader, &hr);
        AVIOContext *pb = nullptr;
        check(pin.GetAVIOContext(&pb) == S_OK, "create canceled-read AVIO");
        BYTE buffer[16] = {};
        check(pin.BeginReadFlush() == S_OK, "begin input read flush");
        check(avio_read(pb, buffer, 3) == AVERROR(EAGAIN), "read during flush is reported as a retryable cancel");
        check(pin.EndReadFlush() == S_OK, "end input read flush");
        check(avio_seek(pb, 0, SEEK_SET) == 0, "seek after canceled read");
        check(avio_read(pb, buffer, sizeof(buffer)) == (int)reader.data.size() &&
                  memcmp(buffer, reader.data.data(), reader.data.size()) == 0,
              "input reads normally after a canceled read");
        check(avio_read(pb, buffer, sizeof(buffer)) == AVERROR_EOF && !pb->error,
              "end of input is still reported as EOF after a canceled read");
    }
    puts("PASS: upstream time seek/reset, EOF/error reset, failed seek retention, progressive input byte positions, "
         "EOF after canceled read");
}

struct SeekDemuxer : CBaseDemuxer
{
    std::atomic<HRESULT> seekResult{S_OK};
    bool seekable = true;
    std::atomic<int> seeks{0}, reads{0};
    CAMEvent readDone{TRUE};
    explicit SeekDemuxer(CCritSec *lock) : CBaseDemuxer(NAME("seek test"), lock) {}
    STDMETHODIMP Open(LPCOLESTR, LPCOLESTR, LPCOLESTR) override { return S_OK; }
    REFERENCE_TIME GetDuration() const override { return 100000000; }
    STDMETHODIMP GetNextPacket(Packet **packet) override
    {
        ++reads;
        *packet = nullptr;
        readDone.Set();
        return E_FAIL;
    }
    STDMETHODIMP Seek(REFERENCE_TIME) override
    {
        ++seeks;
        return seekResult.load();
    }
    STDMETHODIMP Reset() override { return S_OK; }
    bool IsSeekable() const override { return seekable; }
    const char *GetContainerFormat() const override { return "mpegts"; }
    const stream *SelectVideoStream() override { return nullptr; }
    const stream *SelectVideoELStream(DWORD) override { return nullptr; }
    const stream *SelectAudioStream(std::list<std::string>) override { return nullptr; }
    const stream *SelectSubtitleStream(std::list<CSubtitleSelector>, std::string) override { return nullptr; }
};

struct SplitterTest : CLAVSplitter
{
    using CLAVSplitter::Close;
    using CLAVSplitter::SetPositionsInternal;
    explicit SplitterTest(HRESULT *hr) : CLAVSplitter(nullptr, hr) { SetRuntimeConfig(TRUE); }
    void start(SeekDemuxer *demuxer, bool waitForInit = true)
    {
        demuxer->AddRef();
        m_pDemuxer = demuxer;
        m_ePlaybackInit.Reset();
        check(Create(), "create demux worker");
        if (waitForInit)
            wait();
    }
    void replaceInput(CLAVInputPin *pin) { delete m_pInput; m_pInput = pin; }
    void startPosition(REFERENCE_TIME position) { m_rtNewStart = position; }
    void eventSink(IMediaEventSink *sink) { m_pSink = sink; }
    void wait() { check(m_ePlaybackInit.Wait(5000), "demux worker finishes seek or startup"); }
    bool retained(REFERENCE_TIME start, REFERENCE_TIME stop, BOOL stopValid) const
    {
        return m_rtStart == start && m_rtCurrent == start && m_rtNewStart == start && m_rtStop == stop &&
               m_rtNewStop == stop && m_bStopValid == stopValid;
    }
    void useTimestampFilter(SeekDemuxer *demuxer, const std::vector<CLAVOutputPin *> &pins)
    {
        m_pDemuxer = demuxer;
        m_pActivePins = pins;
    }
    void releaseTimestampFilter()
    {
        m_pActivePins.clear();
        m_pDemuxer = nullptr;
    }
    // Runs one packet through the discontinuity filter and reports whether it
    // asked for a discontinuity downstream.
    REFERENCE_TIME filterTimestamp(CLAVOutputPin *pin, DWORD streamId, REFERENCE_TIME rt, bool &resetDownstream)
    {
        Packet packet;
        packet.StreamId = streamId;
        packet.rtStart = packet.rtStop = rt;
        m_bDiscontinuitySent.insert(streamId);
        FilterTimestampDiscontinuity(pin, &packet);
        resetDownstream = m_bDiscontinuitySent.empty();
        return packet.rtStart;
    }
};

struct BlockingDemuxer : SeekDemuxer
{
    InputPinTest *input;
    bool blockInStart;
    std::atomic<int> seekRead{0};
    BlockingDemuxer(CCritSec *lock, InputPinTest *pin, bool startup)
        : SeekDemuxer(lock), input(pin), blockInStart(startup) {}
    STDMETHODIMP Start() override
    {
        if (blockInStart)
        {
            BYTE byte;
            input->read(&byte, 1);
        }
        return S_OK;
    }
    STDMETHODIMP GetNextPacket(Packet **packet) override
    {
        BYTE byte;
        *packet = nullptr;
        input->read(&byte, 1);
        return E_FAIL;
    }
    STDMETHODIMP Seek(REFERENCE_TIME) override
    {
        BYTE byte;
        seekRead = input->read(&byte, 1);
        return seekRead == 1 ? seekResult.load() : E_FAIL;
    }
};

struct EventSink : IMediaEventSink
{
    std::atomic<int> errorAborts{0};
    STDMETHODIMP QueryInterface(REFIID, void **) override { return E_NOINTERFACE; }
    STDMETHODIMP_(ULONG) AddRef() override { return 1; }
    STDMETHODIMP_(ULONG) Release() override { return 1; }
    STDMETHODIMP Notify(long code, LONG_PTR, LONG_PTR) override
    {
        if (code == EC_ERRORABORT)
            ++errorAborts;
        return S_OK;
    }
};

static void blockedInputTests()
{
    // Cover ordinary playback, initialization before PlaybackInit is signaled,
    // close, seeking that needs to read again after canceling the old read, and
    // a stop that cancels the seek a restart performs before playback resumes.
    for (int action : {0, 1, 2, 3, 4, 5})
    {
        Reader reader;
        reader.blockNextRead = true;
        EventSink events;
        {
            HRESULT hr = S_OK;
            SplitterTest filter(&hr);
            filter.eventSink(&events);
            auto *pin = new InputPinTest(&filter, &reader, &hr);
            filter.replaceInput(pin);
            auto *demuxer = new BlockingDemuxer(&filter, pin, action == 1);
            if (action == 4)
                demuxer->seekResult = E_ACCESSDENIED;
            if (action == 5)
                filter.startPosition(10000000); // Restart: the worker seeks before playing.
            filter.start(demuxer, action != 1 && action != 5);
            check(reader.readEntered.Wait(2000), "worker enters blocking SyncRead");
            CAMEvent done{TRUE};
            HRESULT result = E_FAIL;
            std::thread caller([&] {
                if (action == 2)
                    result = filter.Close();
                else if (action == 3 || action == 4)
                {
                    LONGLONG position = 10000000;
                    result = filter.SetPositions(&position, AM_SEEKING_AbsolutePositioning,
                                                 nullptr, AM_SEEKING_NoPositioning);
                }
                else
                    result = filter.Stop();
                done.Set();
            });
            const bool completed = done.Wait(2000);
            // Allow a broken implementation to unwind before failing the test.
            reader.releaseRead.Set();
            caller.join();
            check(completed && result == (action == 4 ? E_ACCESSDENIED : S_OK),
                  "stop/close/seek cancels input without an external release and reports the operation result");
            check(reader.flushBegins == 1 && reader.flushEnds == 1 && !reader.flushing,
                  "canceled input is flushed and resumed exactly once");
            if (action == 3 || action == 4)
            {
                filter.wait();
                check(demuxer->seekRead == 1, "seek can read upstream input before output flush ends");
            }
            if (action == 5)
                check(demuxer->seekRead < 0, "stop cancels the restart seek's blocked read");
        }
        // The worker has exited with the filter, so every notification is in.
        check(events.errorAborts == (action == 4 ? 1 : 0),
              "only a real seek failure aborts playback; a stop canceling the restart seek does not");
        check(reader.flushBegins == reader.flushEnds && !reader.flushing,
              "teardown leaves the upstream reader out of flushing state");
    }
    puts("PASS: blocking input cancellation on stop, startup stop, close, seek and restart seek; "
         "read resumes during seek; no error abort for a stop");
}

static void seekTests()
{
    HRESULT hr = S_OK;
    SplitterTest filter(&hr);
    check(SUCCEEDED(hr), "construct seek test splitter");
    auto *demuxer = new SeekDemuxer(&filter);
    filter.start(demuxer);
    check(demuxer->readDone.Wait(5000), "initial read finishes");
    demuxer->readDone.Reset();
    LONGLONG current = 10000000, stop = 90000000;
    check(filter.SetPositions(&current, AM_SEEKING_AbsolutePositioning, &stop, AM_SEEKING_AbsolutePositioning) == S_OK,
          "successful worker seek reaches caller");
    filter.wait();
    check(demuxer->readDone.Wait(5000), "successful seek resumes packet reading");
    check(filter.retained(current, stop, TRUE), "successful seek publishes new segment state");
    demuxer->seekResult = E_ACCESSDENIED;
    const int reads = demuxer->reads;
    current = 20000000;
    stop = 80000000;
    check(filter.SetPositions(&current, AM_SEEKING_AbsolutePositioning, &stop, AM_SEEKING_AbsolutePositioning) ==
              E_ACCESSDENIED,
          "worker seek failure reaches IMediaSeeking caller");
    filter.wait();
    check(filter.retained(10000000, 90000000, TRUE), "failed seek restores position and stop state");
    check(demuxer->reads == reads, "failed seek does not read packets for a false new segment");
    const int seeks = demuxer->seeks;
    int otherCaller = 0;
    check(filter.SetPositionsInternal(&otherCaller, &current, AM_SEEKING_AbsolutePositioning, &stop,
                                     AM_SEEKING_AbsolutePositioning) == E_ACCESSDENIED,
          "another caller does not see cached success for a failed seek");
    filter.wait();
    check(demuxer->seeks == seeks + 1, "failed seek is retried");
    LONGLONG previous = 10000000, previousStop = 90000000;
    int previousCaller = 0;
    check(filter.SetPositionsInternal(&previousCaller, &previous, AM_SEEKING_AbsolutePositioning, &previousStop,
                                     AM_SEEKING_AbsolutePositioning) == E_ACCESSDENIED,
          "last successful target also needs a real seek after failure");
    filter.wait();
    check(demuxer->seeks == seeks + 2, "failed seek invalidates previous successful target cache");
    demuxer->seekResult = S_OK;
    demuxer->readDone.Reset();
    check(filter.SetPositions(&current, AM_SEEKING_AbsolutePositioning, &stop, AM_SEEKING_AbsolutePositioning) == S_OK,
          "worker accepts recovery seek");
    filter.wait();
    check(demuxer->readDone.Wait(5000), "recovery seek resumes packet reading");
    check(filter.retained(current, stop, TRUE), "recovery seek updates segment state");
    puts("PASS: worker seek result, state rollback, halted delivery, failure retry, recovery");
}

static void unseekableSeekTests()
{
    HRESULT hr = S_OK;
    SplitterTest filter(&hr);
    check(SUCCEEDED(hr), "construct unseekable test splitter");
    auto *demuxer = new SeekDemuxer(&filter);
    demuxer->seekable = false;
    filter.start(demuxer);
    check(demuxer->readDone.Wait(5000), "unseekable initial read finishes");
    demuxer->readDone.Reset();
    LONGLONG current = 10000000, stop = 90000000;
    check(filter.SetPositions(&current, AM_SEEKING_AbsolutePositioning, &stop, AM_SEEKING_AbsolutePositioning) == S_OK,
          "unseekable source accepts a seek that succeeds");
    filter.wait();
    check(demuxer->readDone.Wait(5000), "unseekable source reads after successful seek");
    demuxer->readDone.Reset();
    demuxer->seekResult = E_FAIL;
    const int reads = demuxer->reads;
    current = 20000000;
    stop = 80000000;
    check(filter.SetPositions(&current, AM_SEEKING_AbsolutePositioning, &stop, AM_SEEKING_AbsolutePositioning) ==
              E_FAIL,
          "unseekable seek failure reaches IMediaSeeking caller");
    filter.wait();
    check(filter.retained(10000000, 90000000, TRUE), "unseekable failure keeps the previous segment");
    check(demuxer->readDone.Wait(5000) && demuxer->reads > reads, "unseekable failure keeps playback running");
    const int seeks = demuxer->seeks;
    check(filter.SetPositions(&current, AM_SEEKING_AbsolutePositioning, &stop, AM_SEEKING_AbsolutePositioning) ==
              E_FAIL,
          "failed unseekable target is not cached as a success");
    filter.wait();
    check(demuxer->seeks == seeks + 1, "failed unseekable seek is retried");
    puts("PASS: unseekable seek failure reported, previous segment kept, playback continues");
}

struct ParserPinTest : CLAVOutputPin
{
    ParserPinTest(CLAVSplitter *filter, std::deque<CMediaType> &types, HRESULT *hr,
                  CBaseDemuxer::StreamType type = CBaseDemuxer::audio)
        : CLAVOutputPin(types, L"test PCM", filter, filter, hr, type, "mpegts")
    {
        check(SUCCEEDED(SetMediaType(&types.front())), "set planar PCM media type");
    }
    Packet *pop() { return m_queue.Get(); }
    size_t queued() { return m_queue.Size(); }
    size_t queueBytes() { return m_queue.DataSize(); }
    void attachAllocator(IMemAllocator *allocator)
    {
        m_pAllocator = allocator;
        allocator->AddRef();
        m_bPacketAllocator = TRUE;
    }
    void detachAllocator()
    {
        m_pAllocator->Decommit();
        m_pAllocator->Release();
        m_pAllocator = nullptr;
    }
    void startOutput() { check(CAMThread::Create(), "start output worker"); }
    void stopOutput() { CAMThread::CallWorker(CMD_EXIT); CAMThread::Close(); }
};

static void h264EOFTests(CLAVSplitter &filter)
{
    CMediaType mt;
    mt.SetType(&MEDIATYPE_Video);
    mt.SetSubtype(&MEDIASUBTYPE_AVC1);
    std::deque<CMediaType> types{mt};
    HRESULT hr = S_OK;
    ParserPinTest pin(&filter, types, &hr, CBaseDemuxer::video);
    CStreamParser parser(&pin, "mpegts");
    auto feed = [&](const std::vector<BYTE> &bytes, REFERENCE_TIME time) {
        auto *packet = new Packet();
        check(packet->SetData(bytes.data(), static_cast<int>(bytes.size())) == 0, "allocate H264 input");
        packet->StreamId = 42;
        packet->rtStart = time;
        packet->rtStop = time + 333667;
        packet->bSyncPoint = TRUE;
        packet->bDiscontinuity = TRUE;
        check(parser.Parse(MEDIASUBTYPE_AVC1, packet) == S_OK, "parse H264 input");
    };
    auto expect = [&](const std::vector<BYTE> &bytes, REFERENCE_TIME time) {
        check(pin.queued() > 0, "H264 output precedes EOS");
        std::unique_ptr<Packet> packet(pin.pop());
        check(packet && packet->GetDataSize() == static_cast<int>(bytes.size()) &&
                  memcmp(packet->GetData(), bytes.data(), bytes.size()) == 0,
              "H264 output contains every length-prefixed NAL in order");
        check(packet->StreamId == 42 && packet->rtStart == time && packet->rtStop == time + 333667 &&
                  packet->bSyncPoint && packet->bDiscontinuity,
              "H264 output preserves timestamps and flags");
    };
    auto expectEOS = [&] {
        check(pin.queued() == 1 && pin.pop() == nullptr, "exactly one EOS follows the last H264 access unit");
    };

    // A single NAL never sees a following start code before EOF.
    for (int prefix : {3, 4})
    {
        std::vector<BYTE> bytes(prefix - 1, 0);
        bytes.insert(bytes.end(), {1, 0x65, 0x88, 0x84, 0x21});
        feed(bytes, 1000000);
        check(pin.queued() == 0, "final NAL is held until EOF");
        parser.Parse(MEDIASUBTYPE_AVC1, nullptr);
        expect({0, 0, 0, 4, 0x65, 0x88, 0x84, 0x21}, 1000000);
        expectEOS();
    }

    // Drain both an already queued AUD/access unit and the final buffered NAL.
    feed({0, 0, 1, 9, 0xF0, 0, 0, 1, 0x65, 0x88, 0x84, 0x21}, 2000000);
    feed({0, 0, 1, 9, 0xF0, 0, 0, 1, 0x41, 0x88, 0x84, 0x22}, 2333667);
    parser.Parse(MEDIASUBTYPE_AVC1, nullptr);
    expect({0, 0, 0, 2, 9, 0xF0, 0, 0, 0, 4, 0x65, 0x88, 0x84, 0x21}, 2000000);
    expect({0, 0, 0, 2, 9, 0xF0, 0, 0, 0, 4, 0x41, 0x88, 0x84, 0x22}, 2333667);
    expectEOS();

    // A seek flush discards old data rather than delivering it at EOF.
    feed({0, 0, 1, 0x65, 0x88, 0x84, 0x21}, 3000000);
    parser.Flush();
    parser.Parse(MEDIASUBTYPE_AVC1, nullptr);
    expectEOS();
    parser.Parse(MEDIASUBTYPE_AVC1, nullptr);
    expectEOS();
    puts("PASS: H264 EOF drains final NAL/access units with timestamps; flush discards buffered data");
}

static void freePCM(void *opaque, uint8_t *data)
{
    --*static_cast<int *>(opaque);
    av_free(data);
}

static Packet *planarPacket(int &live, const std::vector<int16_t> &samples)
{
    AVPacket source = {};
    source.size = static_cast<int>(samples.size() * sizeof(int16_t));
    source.data = static_cast<uint8_t *>(av_mallocz(source.size + AV_INPUT_BUFFER_PADDING_SIZE));
    memcpy(source.data, samples.data(), source.size);
    source.buf = av_buffer_create(source.data, source.size, freePCM, &live, 0);
    ++live;
    auto *packet = new Packet();
    check(packet->SetPacket(&source) == 0, "reference planar input buffer");
    av_packet_unref(&source);
    packet->dwFlags = LAV_PACKET_PLANAR_PCM;
    packet->StreamId = 42;
    packet->rtStart = 1000000;
    packet->rtStop = 2000000;
    return packet;
}

static Packet *bytePacket(int &live, const std::vector<BYTE> &bytes)
{
    AVPacket source = {};
    source.size = static_cast<int>(bytes.size());
    source.data = static_cast<uint8_t *>(av_mallocz(source.size + AV_INPUT_BUFFER_PADDING_SIZE));
    check(source.data != nullptr, "allocate byte packet");
    if (!bytes.empty())
        memcpy(source.data, bytes.data(), bytes.size());
    source.buf = av_buffer_create(source.data, source.size, freePCM, &live, 0);
    check(source.buf != nullptr, "reference byte packet");
    ++live;
    auto *packet = new Packet();
    const int result = packet->SetPacket(&source);
    av_packet_unref(&source);
    check(result == 0, "copy byte packet reference");
    packet->StreamId = 42;
    packet->rtStart = 1000000;
    packet->rtStop = 2000000;
    packet->bDiscontinuity = packet->bSyncPoint = TRUE;
    return packet;
}

static void audioHeaderTests(CLAVSplitter &filter)
{
    Packet empty;
    check(empty.RemoveHead(0) == 0 && empty.RemoveHead(1) < 0 && empty.GetDataSize() == 0,
          "empty packet head removal is bounded");
    Packet bounded;
    const BYTE data[] = {1, 2, 3};
    check(bounded.SetData(data, sizeof(data)) == 0, "allocate bounded packet");
    BYTE *original = bounded.GetData();
    check(bounded.RemoveHead(-1) < 0 && bounded.RemoveHead(4) < 0 &&
              bounded.GetData() == original && bounded.GetDataSize() == 3,
          "invalid head removal preserves pointer and length");
    check(bounded.RemoveHead(3) == 0 && bounded.GetDataSize() == 0 && bounded.RemoveHead(1) < 0,
          "exact head removal cannot underflow");

    for (int format = 0; format < 4; ++format)
    {
        const GUID subtype = format < 2 ? MEDIASUBTYPE_AAC :
                             format == 2 ? MEDIASUBTYPE_HDMV_LPCM_AUDIO : MEDIASUBTYPE_DVD_LPCM_AUDIO;
        const int header = format == 0 ? 7 : format == 1 ? 9 : format == 2 ? 4 : 3;
        CMediaType mt;
        mt.SetType(&MEDIATYPE_Audio);
        mt.SetSubtype(&subtype);
        std::deque<CMediaType> types{mt};
        HRESULT hr = S_OK;
        ParserPinTest pin(&filter, types, &hr);
        CStreamParser parser(&pin, "mpegts");
        int live = 0;
        for (int size = 0; size <= header + 3; ++size)
        {
            std::vector<BYTE> bytes(size, 0x22);
            if (format < 2 && size > 0)
                bytes[0] = 0xff;
            if (format < 2 && size > 1)
                bytes[1] = format == 0 ? 0xf1 : 0xf0;
            parser.Parse(subtype, bytePacket(live, bytes));
            // One byte cannot identify ADTS; retain it as raw AAC without any
            // header access. Recognizable but truncated ADTS must be discarded.
            const bool raw = format < 2 && size == 1;
            if (!raw && size <= header)
                check(pin.queued() == 0 && pin.queueBytes() == 0 && live == 0,
                      "incomplete/header-only audio is dropped and its reference released");
            else
            {
                const int payloadSize = raw ? size : size - header;
                check(pin.queueBytes() == static_cast<size_t>(payloadSize), "audio queue byte count stays bounded");
                std::unique_ptr<Packet> packet(pin.pop());
                check(packet && packet->GetDataSize() == payloadSize &&
                          memcmp(packet->GetData(), bytes.data() + (raw ? 0 : header), payloadSize) == 0,
                      "valid audio retains exactly its payload");
                check(packet->StreamId == 42 && packet->rtStart == 1000000 && packet->rtStop == 2000000 &&
                          packet->bDiscontinuity && packet->bSyncPoint,
                      "audio metadata survives header removal");
                packet.reset();
                check(live == 0 && pin.queueBytes() == 0, "audio output reference is released once");
            }
        }
    }

    AVCodecParserContext *aac = av_parser_init(AV_CODEC_ID_AAC);
    AVCodecContext *codec = avcodec_alloc_context3(nullptr);
    check(aac && codec, "create real FFmpeg AAC parser");
    codec->codec_id = AV_CODEC_ID_AAC;
    BYTE truncated[7 + AV_INPUT_BUFFER_PADDING_SIZE] = {0xff, 0xf0, 0x50, 0x80, 0x02, 0x9f, 0xfc};
    BYTE *out = nullptr;
    int size = 0;
    av_parser_parse2(aac, codec, &out, &size, truncated, 7, 0, 0, 0);
    av_parser_parse2(aac, codec, &out, &size, nullptr, 0, AV_NOPTS_VALUE, AV_NOPTS_VALUE, -1);
    check(size == 7, "FFmpeg EOF emits the incomplete CRC-protected header");
    {
        CMediaType mt;
        mt.SetType(&MEDIATYPE_Audio);
        mt.SetSubtype(&MEDIASUBTYPE_AAC);
        std::deque<CMediaType> types{mt};
        HRESULT hr = S_OK;
        ParserPinTest pin(&filter, types, &hr);
        CStreamParser parser(&pin, "mpegts");
        int live = 0;
        parser.Parse(MEDIASUBTYPE_AAC, bytePacket(live, std::vector<BYTE>(out, out + size)));
        check(pin.queued() == 0 && pin.queueBytes() == 0 && live == 0,
              "FFmpeg's truncated EOF packet never reaches the delivery queue");
    }
    av_parser_close(aac);
    avcodec_free_context(&codec);
    puts("PASS: bounded packet head removal, AAC CRC/non-CRC and LPCM headers, real FFmpeg EOF, buffer ownership");
}

struct DeliveryAllocator : CPacketAllocator
{
    CAMEvent bufferObtained{TRUE};
    explicit DeliveryAllocator(HRESULT *hr) : CPacketAllocator(NAME("delivery test allocator"), nullptr, hr) {}
    STDMETHODIMP GetBuffer(IMediaSample **sample, REFERENCE_TIME *start, REFERENCE_TIME *end, DWORD flags) override
    {
        const HRESULT hr = CPacketAllocator::GetBuffer(sample, start, end, flags);
        bufferObtained.Set();
        return hr;
    }
};

static void mediaTypeStopTests(CLAVSplitter &filter)
{
    for (int iteration = 0; iteration < 10; ++iteration)
    {
        CMediaType initial;
        initial.SetType(&MEDIATYPE_Audio);
        initial.SetSubtype(&MEDIASUBTYPE_AAC);
        CMediaType changed = initial;
        changed.SetSubtype(&MEDIASUBTYPE_PCM);
        changed.SetFormatType(&FORMAT_WaveFormatEx);
        auto *wf = reinterpret_cast<WAVEFORMATEX *>(changed.AllocFormatBuffer(sizeof(WAVEFORMATEX)));
        *wf = {};
        wf->nChannels = 2;
        wf->nSamplesPerSec = 48000;
        std::deque<CMediaType> types{initial};
        HRESULT hr = S_OK;
        ParserPinTest pin(&filter, types, &hr);
        auto *allocator = new DeliveryAllocator(&hr);
        allocator->AddRef();
        ALLOCATOR_PROPERTIES request = {1, 256, 1, 0}, actual = {};
        check(allocator->SetProperties(&request, &actual) == S_OK && allocator->Commit() == S_OK,
              "commit delivery test allocator");
        pin.attachAllocator(allocator);
        pin.startOutput();
        int live = 0;
        filter.Lock();
        Packet *packet = bytePacket(live, {1, 2, 3, 4});
        packet->pmt = CreateMediaType(&changed);
        pin.QueueFromParser(packet);
        const bool gotBuffer = allocator->bufferObtained.Wait(2000);
        pin.DeliverBeginFlush();
        pin.DeliverEndFlush();
        CAMEvent stopped{TRUE};
        std::thread stopper([&] { pin.stopOutput(); stopped.Set(); });
        const bool stoppedWhileLocked = stopped.Wait(2000);
        // Unwind even if the regression reappears, instead of hanging the suite.
        filter.Unlock();
        stopper.join();
        const CMediaType snapshot = pin.GetActiveMediaType();
        CMediaType enumerated;
        const bool metadataUpdated = pin.GetMediaType(0, &enumerated) == S_OK && enumerated == changed &&
                                     snapshot == changed && pin.CheckMediaType(&changed) == S_OK;
        pin.SetMediaType(&initial);
        const bool snapshotOwned = snapshot == changed;
        pin.detachAllocator();
        allocator->Release();
        check(gotBuffer && stoppedWhileLocked, "format-changing delivery exits while the filter lock is held");
        check(metadataUpdated && snapshotOwned, "dynamic media type is published and snapshots own their format data");
        check(live == 0, "stopping format-changing delivery releases the packet sample");
    }
    puts("PASS: format-changing delivery/flush/stop under the filter lock, media type snapshots and packet ownership");
}

static void pcmTests(CLAVSplitter &filter)
{
    for (WORD channels : {WORD(1), WORD(2), WORD(3)})
    {
        CMediaType mt;
        mt.SetType(&MEDIATYPE_Audio);
        mt.SetSubtype(&MEDIASUBTYPE_PCM);
        mt.SetFormatType(&FORMAT_WaveFormatEx);
        auto *wf = reinterpret_cast<WAVEFORMATEX *>(mt.AllocFormatBuffer(sizeof(WAVEFORMATEX)));
        *wf = {};
        wf->wFormatTag = WAVE_FORMAT_PCM;
        wf->nChannels = channels;
        wf->nSamplesPerSec = 48000;
        wf->wBitsPerSample = 16;
        wf->nBlockAlign = channels * 2;
        std::deque<CMediaType> types{mt};
        HRESULT hr = S_OK;
        ParserPinTest pin(&filter, types, &hr);
        check(SUCCEEDED(hr), "construct planar PCM output pin");
        CStreamParser parser(&pin, "mpegts");
        std::vector<int16_t> planar, interleaved;
        for (int channel = 0; channel < channels; ++channel)
            for (int sample = 1; sample <= 3; ++sample)
                planar.push_back(static_cast<int16_t>(channel * 10 + sample));
        for (int sample = 1; sample <= 3; ++sample)
            for (int channel = 0; channel < channels; ++channel)
                interleaved.push_back(static_cast<int16_t>(channel * 10 + sample));
        int live = 0;
        for (int iteration = 0; iteration < 1000; ++iteration)
        {
            check(parser.Parse(MEDIASUBTYPE_PCM, planarPacket(live, planar)) == S_OK, "convert planar PCM");
            check(live == (channels == 1 ? 1 : 0), "converted input is released immediately");
            std::unique_ptr<Packet> out(pin.pop());
            check(out && out->GetDataSize() == static_cast<int>(interleaved.size() * sizeof(int16_t)),
                  "PCM output size");
            check(memcmp(out->GetData(), interleaved.data(), out->GetDataSize()) == 0, "PCM channel interleaving");
            check(out->StreamId == 42 && out->rtStart == 1000000 && out->rtStop == 2000000,
                  "PCM timestamps and stream preserved");
            out.reset();
            check(live == 0, "all PCM input buffers released");
        }
    }
    puts("PASS: mono passthrough, stereo/three-channel interleaving, 3000 PCM input buffer releases");
}

struct TimedPacket
{
    REFERENCE_TIME rt;
    int stream;
};

// Video every frame and audio every AAC frame for 80 s from the segment start, in
// timestamp order, with the audio left out between gapStart and gapEnd. Times
// at or after jumpAt are moved by jump on both streams.
static std::vector<TimedPacket> timedPackets(REFERENCE_TIME gapStart, REFERENCE_TIME gapEnd, REFERENCE_TIME jumpAt,
                                             REFERENCE_TIME jump)
{
    const REFERENCE_TIME end = 800000000;
    const REFERENCE_TIME frame = 333667, aacFrame = 213333;
    std::vector<TimedPacket> packets;
    for (REFERENCE_TIME rt = 0; rt < end; rt += frame)
        packets.push_back({rt, 0});
    for (REFERENCE_TIME rt = 0; rt < end; rt += aacFrame)
        if (rt < gapStart || rt >= gapEnd)
            packets.push_back({rt, 1});
    std::stable_sort(packets.begin(), packets.end(),
                     [](const TimedPacket &a, const TimedPacket &b) { return a.rt < b.rt; });
    for (auto &packet : packets)
        if (packet.rt >= jumpAt)
            packet.rt += jump;
    return packets;
}

static void timestampDiscontinuityTests()
{
    HRESULT hr = S_OK;
    SplitterTest filter(&hr);
    check(SUCCEEDED(hr), "construct timestamp filter splitter");
    CMediaType mt;
    mt.SetType(&MEDIATYPE_Audio);
    mt.SetSubtype(&MEDIASUBTYPE_PCM);
    mt.SetFormatType(&FORMAT_WaveFormatEx);
    auto *wf = reinterpret_cast<WAVEFORMATEX *>(mt.AllocFormatBuffer(sizeof(WAVEFORMATEX)));
    *wf = {};
    wf->wFormatTag = WAVE_FORMAT_PCM;
    wf->nChannels = 2;
    wf->nSamplesPerSec = 48000;
    wf->wBitsPerSample = 16;
    wf->nBlockAlign = 4;
    std::deque<CMediaType> types{mt};
    auto *demuxer = new SeekDemuxer(&filter);
    demuxer->AddRef();

    auto run = [&](const std::vector<TimedPacket> &packets, std::vector<REFERENCE_TIME> &delivered, int &resets) {
        HRESULT pinHr = S_OK;
        ParserPinTest video(&filter, types, &pinHr), audio(&filter, types, &pinHr);
        check(SUCCEEDED(pinHr), "construct timestamp filter pins");
        CLAVOutputPin *pins[] = {&video, &audio};
        filter.useTimestampFilter(demuxer, {&video, &audio});
        delivered.clear();
        resets = 0;
        for (const auto &packet : packets)
        {
            bool reset = false;
            delivered.push_back(filter.filterTimestamp(pins[packet.stream], packet.stream, packet.rt, reset));
            resets += reset;
        }
        filter.releaseTimestampFilter();
    };

    // The commentary track of the recording that showed this: PID 0x111 left
    // the PMT at 1801.728 s and came back at 1831.765 s while video went on;
    // the packets here start 1780 s into that recording.
    std::vector<REFERENCE_TIME> delivered;
    int resets = 0;
    auto packets = timedPackets(217280000, 517650000, _I64_MAX, 0);
    run(packets, delivered, resets);
    check(resets == 0, "a gap in one stream does not reset downstream");
    for (size_t i = 0; i < packets.size(); ++i)
        check(delivered[i] == packets[i].rt, "a gap in one stream leaves all timestamps unchanged");

    // A program boundary moves every stream back by 1000 s. The streams must
    // keep running on from where they were.
    const REFERENCE_TIME jumpAt = 400000000, jump = -10000000000;
    packets = timedPackets(_I64_MAX, _I64_MAX, jumpAt, jump);
    run(packets, delivered, resets);
    check(resets == 1, "a jump on all streams resets downstream once");
    REFERENCE_TIME last[2] = {AV_NOPTS_VALUE, AV_NOPTS_VALUE};
    for (size_t i = 0; i < packets.size(); ++i)
    {
        REFERENCE_TIME &prev = last[packets[i].stream];
        // The stream that jumps first is lined up on its previous packet, so the
        // others can land up to one of its frames early.
        check(prev == AV_NOPTS_VALUE || _abs64(delivered[i] - prev) <= 333667,
              "timestamps stay continuous across a jump on all streams");
        prev = delivered[i];
    }
    check(last[0] > jumpAt + 300000000 && last[1] > jumpAt + 300000000,
          "timestamps after a jump on all streams advance in real time");

    // After a seek the shared offset is unset until an A/V packet comes in. A
    // pending caption can be handed over before that, when the next caption PES
    // closes it; its times must come through as they are.
    {
        SplitterTest seeked(&hr);
        check(SUCCEEDED(hr), "construct seeked timestamp filter splitter");
        HRESULT pinHr = S_OK;
        ParserPinTest video(&seeked, types, &pinHr), caption(&seeked, types, &pinHr, CBaseDemuxer::subpic);
        check(SUCCEEDED(pinHr) && caption.IsSubtitlePin(), "construct caption timestamp filter pin");
        seeked.useTimestampFilter(demuxer, {&video, &caption});
        bool reset = false;
        // Times are relative to the segment start, as DeliverPacket passes them.
        check(seeked.filterTimestamp(&caption, 2, 1000000, reset) == 1000000,
              "a caption before any A/V packet keeps its timestamp");
        check(seeked.filterTimestamp(&video, 0, 1200000, reset) == 1200000,
              "the first A/V packet after a caption keeps its timestamp");
        check(seeked.filterTimestamp(&caption, 2, 3000000, reset) == 3000000,
              "a caption after the first A/V packet keeps its timestamp");
        seeked.releaseTimestampFilter();
    }

    demuxer->Release();
    puts("PASS: a gap in one stream keeps timestamps, a jump on all streams is still smoothed over, "
         "a caption ahead of A/V keeps its timestamp");
}

int main()
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    try
    {
        HRESULT hr = S_OK;
        CLAVSplitter filter(nullptr, &hr);
        check(SUCCEEDED(hr), "construct splitter");
        filter.SetRuntimeConfig(TRUE);
        inputTests(filter);
        inputSeekTests(filter);
        blockedInputTests();
        seekTests();
        unseekableSeekTests();
        audioHeaderTests(filter);
        mediaTypeStopTests(filter);
        pcmTests(filter);
        h264EOFTests(filter);
        timestampDiscontinuityTests();
        puts("ALL SPLITTER TESTS PASSED");
    }
    catch (const std::exception &e)
    {
        fprintf(stderr, "FAIL: %s\n", e.what());
        CoUninitialize();
        return 1;
    }
    CoUninitialize();
    return 0;
}
