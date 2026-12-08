#include "stdafx.h"
#include "LAVAudio.h"
#include "moreuuids.h"
#include <atomic>
#include <thread>
#include <cstdio>
#include <stdexcept>
#include <vector>
static void check(bool ok, const char *message)
{
    if (!ok)
        throw std::runtime_error(message);
}
struct AudioTest : CLAVAudio
{
    AudioTest(HRESULT *hr)
        : CLAVAudio(nullptr, hr)
    {
    }
    void lockReceive() { m_csReceive.Lock(); }
    void unlockReceive() { m_csReceive.Unlock(); }
    int primeDecoder(const std::vector<BYTE> &bytes, bool consumeOutput = true)
    {
        CAutoLock receive(&m_csReceive);
        AVPacket *packet = av_packet_alloc();
        check(packet && av_new_packet(packet, static_cast<int>(bytes.size())) == 0, "allocate decoder input");
        memcpy(packet->data, bytes.data(), bytes.size());
        packet->pts = 0;
        m_bJustFlushed = FALSE; // Receive normally marks the active segment.
        AVFrame *frame = av_frame_alloc();
        check(frame != nullptr, "allocate decoded frame");
        const int sent = avcodec_send_packet(m_pAVCtx, packet);
        av_packet_free(&packet);
        if (!consumeOutput)
        {
            av_frame_free(&frame);
            check(sent >= 0, "queue input before EOF without receiving its output");
            return 0;
        }
        const int received = sent >= 0 ? avcodec_receive_frame(m_pAVCtx, frame) : sent;
        const int samples = frame->nb_samples;
        av_frame_unref(frame);
        const int next = received >= 0 ? avcodec_receive_frame(m_pAVCtx, frame) : received;
        av_frame_free(&frame);
        check(received >= 0 && next == AVERROR(EAGAIN), "prime decoder and consume its ordinary output");
        return samples;
    }
    HRESULT eof() { CAutoLock receive(&m_csReceive); return ProcessBuffer(nullptr, TRUE); }
    HRESULT resetSegment() { return PerformFlush(); }
    unsigned queuedSamples() const { return m_OutputQueue.nSamples; }
    size_t queuedBytes() const { return m_OutputQueue.bBuffer->GetCount(); }
    int receiveStatus()
    {
        AVFrame *frame = av_frame_alloc();
        const int result = avcodec_receive_frame(m_pAVCtx, frame);
        av_frame_free(&frame);
        return result;
    }
    void checkDecoderSelection(bool requireApplied = false)
    {
        CAutoLock receive(&m_csReceive);
        CAutoLock selection(&m_csDualMono);
        if (!IsDualMonoCapable())
            return;
        int64_t applied = -1;
        check(m_pAVCtx && m_pAVCtx->priv_data &&
                  av_opt_get_int(m_pAVCtx->priv_data, "dual_mono_mode", 0, &applied) >= 0,
              "read actual AAC decoder selection");
        check(applied == m_settings.DualMonoMode || (!requireApplied && m_bDualMonoPending),
              "latest selection is applied or still pending, never lost");
        if (requireApplied)
            check(!m_bDualMonoPending, "applied selection is acknowledged");
    }
    void applyPendingSelection()
    {
        CAutoLock receive(&m_csReceive);
        DWORD mode;
        if (TakePendingDualMonoMode(&mode))
            ApplyDualMonoMode(mode);
    }
};
static CMediaType media(bool aac)
{
    CMediaType mt;
    mt.SetType(&MEDIATYPE_Audio);
    mt.SetSubtype(aac ? &MEDIASUBTYPE_RAW_AAC1 : &MEDIASUBTYPE_PCM_SOWT);
    mt.SetFormatType(&FORMAT_WaveFormatEx);
    auto *wf = reinterpret_cast<WAVEFORMATEX *>(mt.AllocFormatBuffer(sizeof(WAVEFORMATEX)));
    *wf = {};
    wf->wFormatTag = aac ? 0x00ff : WAVE_FORMAT_PCM;
    wf->nChannels = 2;
    wf->nSamplesPerSec = 48000;
    wf->wBitsPerSample = aac ? 0 : 16;
    wf->nBlockAlign = aac ? 1 : 4;
    wf->nAvgBytesPerSec = aac ? 16000 : 192000;
    return mt;
}

static void capabilityAndEOFTests()
{
    HRESULT hr = S_OK;
    AudioTest audio(&hr);
    check(SUCCEEDED(hr), "construct capability test filter");
    audio.SetRuntimeConfig(TRUE);
    auto aac = media(true), latm = aac, pcm = media(false);
    latm.SetSubtype(&MEDIASUBTYPE_LATM_AAC);
    check(SUCCEEDED(audio.SetMediaType(PINDIR_INPUT, &latm)), "initialize LATM decoder");
    DWORD count = 99;
    check(audio.Count(&count) == S_OK && count == 0, "LATM without dual_mono_mode does not advertise selections");
    check(audio.Enable(DualMono_Sub, AMSTREAMSELECTENABLE_ENABLE) == E_NOTIMPL &&
              audio.Info(DualMono_Sub, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr) == E_NOTIMPL,
          "unsupported LATM selection is not reported as successful");
    check(audio.SetDualMonoMode(DualMono_Sub) == S_OK, "retain the AAC preference while LATM is active");
    audio.applyPendingSelection();
    check(SUCCEEDED(audio.SetMediaType(PINDIR_INPUT, &aac)), "switch from LATM to AAC");
    check(audio.Count(&count) == S_OK && count == 3 && audio.GetDualMonoMode() == DualMono_Sub,
          "AAC exposes selections and preserves the stored preference");
    audio.checkDecoderSelection(true);
    check(SUCCEEDED(audio.SetMediaType(PINDIR_INPUT, &pcm)) && audio.Count(&count) == S_OK && count == 0,
          "non-AAC input clears the published capability");

    // These short SILK packets have a 24-sample resampling tail. Ordinary receive
    // has already returned EAGAIN; only decoder draining can release that tail.
    for (int frames = 1; frames <= 3; ++frames)
    {
        AudioTest opus(&hr);
        opus.SetRuntimeConfig(TRUE);
        CMediaType mt = pcm;
        mt.SetSubtype(&MEDIASUBTYPE_OPUS);
        check(SUCCEEDED(opus.SetMediaType(PINDIR_INPUT, &mt)), "initialize Opus decoder");
        const BYTE toc = frames == 1 ? 0x00 : frames == 2 ? 0x08 : 0x10;
        const int totalSamples = frames == 1 ? 480 : frames == 2 ? 960 : 1920;
        const int ordinarySamples = opus.primeDecoder({toc, 0xff, 0xfe});
        // The packet's duration is fixed by its TOC; how much of it the decoder
        // holds back (24 samples with the current FFmpeg) is an implementation
        // detail, so derive the tail instead of hard-coding it.
        const unsigned tail = static_cast<unsigned>(totalSamples - ordinarySamples);
        check(ordinarySamples > 0 && ordinarySamples < totalSamples, "Opus has a delayed tail after ordinary output");
        check(SUCCEEDED(opus.eof()) && opus.queuedSamples() == tail && opus.queuedBytes() == tail * 2 * sizeof(float),
              "production EOF sends the delayed Opus samples to the output queue");
        check(opus.receiveStatus() == AVERROR_EOF, "decoder reaches EOF after draining");
        check(SUCCEEDED(opus.eof()) && opus.queuedSamples() == tail, "repeated EOF does not duplicate delayed samples");
        check(SUCCEEDED(opus.resetSegment()) && opus.queuedSamples() == 0, "seek/segment flush discards old output");
        check(opus.primeDecoder({toc, 0xff, 0xfe}) == ordinarySamples,
              "decoder accepts new input after draining and a segment flush");
        check(SUCCEEDED(opus.eof()) && opus.queuedSamples() == tail, "new segment has its own delayed tail");
    }
    {
        AudioTest pending(&hr);
        pending.SetRuntimeConfig(TRUE);
        CMediaType mt = pcm;
        mt.SetSubtype(&MEDIASUBTYPE_OPUS);
        check(SUCCEEDED(pending.SetMediaType(PINDIR_INPUT, &mt)), "initialize pending-output Opus decoder");
        pending.primeDecoder({0x80, 0xff, 0xfe}, false);
        check(SUCCEEDED(pending.eof()) && pending.queuedSamples() == 120 && pending.receiveStatus() == AVERROR_EOF,
              "EOF also receives ordinary output still pending in the decoder");
    }
    {
        AudioTest empty(&hr);
        empty.SetRuntimeConfig(TRUE);
        check(SUCCEEDED(empty.eof()), "EOF without an initialized decoder is harmless");
        check(SUCCEEDED(empty.SetMediaType(PINDIR_INPUT, &pcm)), "initialize decoder without delay");
        check(SUCCEEDED(empty.eof()) && SUCCEEDED(empty.resetSegment()), "empty decoder can drain and reset");
        check(empty.primeDecoder({1, 0, 2, 0}) == 1, "decode one ordinary PCM sample");
        check(SUCCEEDED(empty.eof()) && empty.queuedSamples() == 0 && empty.receiveStatus() == AVERROR_EOF,
              "decoder without delay drains without creating extra samples");
    }
    puts("PASS: actual AAC/LATM capability, retained selection, Opus EOF tails, repeated EOF and segment recovery");
}
int wmain(int argc, wchar_t **argv)
{
    try
    {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        check(argc == 2, "provide audio DLL path");
        HMODULE dll = LoadLibraryExW(argv[1], nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        check(dll != nullptr, "load built audio DLL");
        auto getClass = reinterpret_cast<HRESULT(STDAPICALLTYPE *)(REFCLSID, REFIID, void **)>(
            GetProcAddress(dll, "DllGetClassObject"));
        check(getClass != nullptr, "audio class factory export");
        CComPtr<IClassFactory> factory;
        check(SUCCEEDED(getClass(__uuidof(CLAVAudio), IID_IClassFactory, reinterpret_cast<void **>(&factory))),
              "audio class factory");
        CComPtr<ILAVAudioSettings> settings;
        check(SUCCEEDED(
                  factory->CreateInstance(nullptr, __uuidof(ILAVAudioSettings), reinterpret_cast<void **>(&settings))),
              "audio settings interface");
        settings->SetRuntimeConfig(TRUE);
        CComPtr<ILAVAudioDualMono> modes;
        check(SUCCEEDED(settings->QueryInterface(&modes)), "built audio dual mono interface");
        check(SUCCEEDED(modes->SetDualMonoMode(DualMono_Sub)) && modes->GetDualMonoMode() == DualMono_Sub,
              "built audio mode control");
        HRESULT hr = S_OK;
        AudioTest audio(&hr);
        check(SUCCEEDED(hr), "construct audio filter");
        audio.SetRuntimeConfig(TRUE);
        capabilityAndEOFTests();
        auto aac = media(true), pcm = media(false);
        check(SUCCEEDED(audio.SetDualMonoMode(DualMono_Main)), "select main before initialization");
        check(SUCCEEDED(audio.SetMediaType(PINDIR_INPUT, &aac)), "initialize AAC");
        audio.checkDecoderSelection(true);
        HANDLE started = CreateEvent(nullptr, TRUE, FALSE, nullptr), done = CreateEvent(nullptr, TRUE, FALSE, nullptr);
        audio.lockReceive();
        std::thread blocked([&] {
            SetEvent(started);
            audio.SetDualMonoMode(DualMono_Sub);
            SetEvent(done);
        });
        WaitForSingleObject(started, INFINITE);
        // The setter must NOT wait for the receive lock. It is called on the
        // player's message thread (property page, IAMStreamSelect::Enable),
        // and a renderer holds Receive() until the sample's presentation time,
        // so waiting here deadlocks the whole player. The decoder change is
        // deferred to the top of the next Receive() instead.
        bool prompt = WaitForSingleObject(done, 5000) == WAIT_OBJECT_0;
        audio.unlockReceive();
        blocked.join();
        CloseHandle(started);
        CloseHandle(done);
        check(prompt, "dual mono setter must not wait for the receive lock");
        check(audio.GetDualMonoMode() == DualMono_Sub, "mode published while receive is held");
        audio.checkDecoderSelection();
        audio.applyPendingSelection();
        audio.checkDecoderSelection(true);
        std::atomic<bool> ok{true};
        struct ThreadJoiner
        {
            std::thread t;
            ~ThreadJoiner()
            {
                if (t.joinable())
                    t.join();
            }
        } changesGuard{std::thread([&] {
            for (int i = 0; i < 5000; ++i)
            {
                if (FAILED(audio.SetDualMonoMode(i % 3)))
                {
                    fprintf(stderr, "mode failed\n");
                    ok = false;
                }
                DWORD count = 0;
                if (FAILED(audio.Count(&count)) || (count != 0 && count != 3))
                {
                    fprintf(stderr, "count failed: %lu\n", count);
                    ok = false;
                }
                WCHAR *name = nullptr;
                HRESULT info = audio.Info(i % 3, nullptr, nullptr, nullptr, nullptr, &name, nullptr, nullptr);
                if (FAILED(info) && info != E_NOTIMPL)
                {
                    fprintf(stderr, "info failed: %08lx\n", info);
                    ok = false;
                }
                CoTaskMemFree(name);
            }
        })};
        for (int i = 0; i < 1000; ++i)
        {
            HRESULT h = audio.SetMediaType(PINDIR_INPUT, i % 2 ? &aac : &pcm);
            if (FAILED(h))
            {
                fprintf(stderr, "init %d failed: %08lx\n", i, h);
                ok = false;
                break;
            }
            // Check the decoder, not just the public setting: reinitialization
            // must not clear a newer request while applying an older snapshot.
            audio.checkDecoderSelection();
        }
        changesGuard.t.join();
        check(ok, "concurrent mode changes and decoder reinitialization");
        check(SUCCEEDED(audio.SetMediaType(PINDIR_INPUT, &aac)), "initialize final AAC decoder");
        audio.checkDecoderSelection(true);
        check(SUCCEEDED(audio.SetDualMonoMode(DualMono_Main)), "select main after reinitialization");
        audio.applyPendingSelection();
        audio.checkDecoderSelection(true);
        check(audio.SetDualMonoMode(3) == E_INVALIDARG, "invalid mode rejected");
        puts("PASS: setter never waits for receive; decoder selection is applied or pending across "
             "5000 mode changes and 1000 decoder reinitializations");
        return 0;
    }
    catch (const std::exception &e)
    {
        fprintf(stderr, "FAIL: %s\n", e.what());
        return 1;
    }
}
