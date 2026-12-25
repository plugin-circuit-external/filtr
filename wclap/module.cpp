/*
    FILT-R as module.wasm: the original's processor, wrapped by the kit's plugin.cpp. FILTR_HEADLESS leaves out the editor,
    which is ui.wasm (editor.cpp). sync.h lists what the two exchange beside parameters and states.
*/

#include "sync.h"

#include <wclap_juce/plugin.h>

#include <clap/plugin-features.h>

namespace
{
using namespace filtr_sync;

/** Runs on the main thread, while the audio thread may be processing. */
struct Page final : wclap_juce::PageExtension
{
    void receive (juce::AudioProcessor& processor, std::uint8_t type, const void* payload, std::size_t size) override
    {
        auto& p = static_cast<FILTRAudioProcessor&> (processor);
        std::span<const uint8_t> bytes (static_cast<const uint8_t*> (payload), size);

        if (type == kPattern)
        {
            ++edits;
            PatternHeader header {};
            PatternContent content;
            if (readPattern (p, bytes, header, content, false))
            {
                // The page has set the parameter to the new average, and that must not move the points again. processBlock does the
                // same when it has set the parameter itself.
                if (header.index == p.pattern->index)
                    p.cutoffDirtyCooldown = 5;
                else if (header.index == p.respattern->index)
                    p.resDirtyCooldown = 5;
                replacePattern (p, header.index, std::move (content));

                const auto isPaintPattern = header.index >= PAINT_PATS_IDX;
                if (! isPaintPattern)
                    sentVersions[(size_t) header.index] = p.getPattern (header.index)->versionID;
                pageEditedState = ! isPaintPattern; // those aren't in the state, but in the settings
                saveSettings |= isPaintPattern;
            }
        }
        else if (type == kSequencer)
        {
            ++received;
            pageEditedState = readSequencer (p, bytes);
        }
        else if (type == kSettings)
        {
            if (Settings settings {}; take (bytes, &settings) && settings != Settings::of (p))
            {
                settings.applyTo (p);
                pageEditedState = true;
            }
        }
        else if (type == kQueue)
        {
            ++received;
            if (Queue queue {}; take (bytes, &queue))
            {
                // Those that wait already keep their time: the page only asks again
                if (queue.cutoff >= 1 && queue.cutoff <= 12 && queue.cutoff != p.queuedPattern)
                    p.queuePattern (queue.cutoff);
                if (queue.resonance >= 1 && queue.resonance <= 12 && queue.resonance != p.queuedResPattern)
                    p.queueResPattern (queue.resonance);
                pageEditedState = true;
            }
        }
        else if (type == kView)
        {
            if (ViewState view {}; take (bytes, &view))
            {
                const auto before = ViewState::of (p);
                view.applyTo (p);
                saveSettings |= view.width != before.width || view.height != before.height || view.scale != before.scale;
            }
        }

        lastReceived = juce::Time::getMillisecondCounter();
        replaceAudioThread (p); // a host that is asleep has no other call for it
    }

    void opened() override
    {
        justOpened = true;
        received = edits = 0;
    }

    void update (juce::AudioProcessor& processor, const Sender& send) override
    {
        auto& p = static_cast<FILTRAudioProcessor&> (processor);

        if (std::exchange (justOpened, false))
        {
            for (auto& wave : sentWaves)
                wave.clear();
            sentStatus = {};
            sentVersions = {};
            spectrumPosition = p.bandsFFTWriteIndex % p.bandsFFTBuffer.size();

            for (int i = 0; i < PAINT_PATS; ++i)
                sendBytes (send, kPattern, writePattern (PAINT_PATS_IDX + i, p.getPaintPatern (i)->getContent()));
            const auto settings = Settings::of (p);
            send (kSettings, &settings, sizeof (settings));
            const auto view = ViewState::of (p);
            send (kView, &view, sizeof (view));
        }

        for (int i = 0; i < numPlayed; ++i)
        {
            auto& pattern = *p.getPattern (i);
            if (const auto version = pattern.versionID; version != sentVersions[(size_t) i])
            {
                sentVersions[(size_t) i] = version;
                sendBytes (send, kPattern, writePattern (i, pattern.getContent(), i < 12 ? p.lcutoff : p.lres, edits, isSequence (p, i)));
            }
        }

        const Status status { received, p.pattern->index, p.respattern->index - 12, p.queuedPattern, p.queuedResPattern, p.sequencer->isOpen, p.playing, p.drawSeek, p.drawStereo,
            (float) p.xenv, (float) p.yenv, (float) p.xenv2, (float) p.yenv2, (float) p.monpos, (float) p.secondsPerBeat, (float) p.srate,
            (float) p.rmsLeft, (float) p.rmsRight };
        if (const auto now = juce::Time::getMillisecondCounter(); status != sentStatus || now - lastStatus > 150) // the page sees that we live
        {
            sentStatus = status;
            lastStatus = now;
            send (kStatus, &status, sizeof (status));
        }

        if (p.uimode == Normal || p.uimode == Seq)
            for (const auto wave : { kBefore, kAfter })
                sendWave (p, wave, p.viewW, send);
        if (p.showAudioKnobs)
            sendWave (p, kMonitor, p.monW, send);
        if (p.showBandsEditor)
            sendSpectrum (p, send);
    }

    /** The original saves its settings when the editor closes, which nobody tells the module. */
    void runMainThread (juce::AudioProcessor& processor) override
    {
        replaceAudioThread (static_cast<FILTRAudioProcessor&> (processor));

        if (saveSettings && juce::Time::getMillisecondCounter() - lastReceived > 1000)
        {
            saveSettings = false;
            static_cast<FILTRAudioProcessor&> (processor).saveSettings();
        }
    }

    bool needsMainThread (juce::AudioProcessor&) const noexcept override
    {
        ++blocks;
        return false;
    }

private:
    /** Main thread. processBlock changes to queued patterns and lets cutoff and resonance move the points. When the host has stopped
        calling it, nobody else would, and the editor would wait for it. */
    void replaceAudioThread (FILTRAudioProcessor& p)
    {
        const auto now = juce::Time::getMillisecondCounter();
        const auto block = blocks.load();
        const auto position = p.beatPos; // moves in every block, also while the transport is stopped

        if (block != lastBlock || position != lastPosition)
        {
            lastBlock = block;
            lastPosition = position;
            stoppedSince = now;
            return;
        }

        if (now - stoppedSince <= 300)
            return;

        // The parameter that belongs to an edit has arrived by now, see receive()
        const auto editIsOver = now - lastReceived > 300 && (p.cutoffDirtyCooldown > 0 || p.resDirtyCooldown > 0);
        const auto value = [&p] (const char* id) { return (double) p.params.getRawParameterValue (id)->load(); };
        if (p.queuedPattern == 0 && p.queuedResPattern == 0 && ! p.cutoffDirty && ! p.resDirty && ! editIsOver
            && value ("cutoff") == p.lcutoff && value ("res") == p.lres)
            return;

        // The kit doesn't wait for this lock: a block that starts now is silent. One that has just run has moved the position
        const juce::ScopedLock lock (p.getCallbackLock());
        if (blocks.load() != block || p.beatPos != position)
            return;

        const auto isQueued = p.queuedPattern != 0 || p.queuedResPattern != 0;
        switchToQueued (p);
        if (p.lFilter != nullptr) // made when the host activates the plugin
            p.onSlider();
        if (editIsOver || isQueued)
            p.cutoffDirtyCooldown = p.resDirtyCooldown = 0; // they count blocks
        if (std::exchange (p.queuedMidiTrigger, false))
            p.startMidiTrigger();
    }

    static void sendBytes (const Sender& send, uint8_t type, const Bytes& bytes) { send (type, bytes.data(), bytes.size()); }

    void sendWave (FILTRAudioProcessor& p, Display wave, int width, const Sender& send)
    {
        const auto& samples = getWave (p, wave);
        levels.resize ((size_t) width);
        std::transform (samples.begin(), samples.begin() + width, levels.begin(), packLevel);
        if (levels == sentWaves[wave])
            return;

        sentWaves[wave] = levels;
        Bytes bytes;
        put (bytes, (uint32_t) wave);
        put (bytes, std::span<const uint16_t> (levels));
        sendBytes (send, kWave, bytes);
    }

    void sendSpectrum (FILTRAudioProcessor& p, const Sender& send)
    {
        std::vector<float> samples;
        // The audio thread adds one first and wraps after that: unwrapped, the end would never come
        for (const auto end = p.bandsFFTWriteIndex % p.bandsFFTBuffer.size(); spectrumPosition != end; spectrumPosition = (spectrumPosition + 1) % p.bandsFFTBuffer.size())
            samples.push_back (p.bandsFFTBuffer[spectrumPosition]);
        if (! samples.empty())
            send (kSpectrum, samples.data(), samples.size() * sizeof (float));
    }

    std::array<std::vector<uint16_t>, 3> sentWaves;
    std::vector<uint16_t> levels;
    Status sentStatus {};
    std::array<uint64_t, numPlayed> sentVersions {}; // no pattern has 0
    size_t spectrumPosition = 0;
    uint32_t received = 0, edits = 0;
    juce::uint32 lastReceived = 0, lastStatus = 0, stoppedSince = 0;
    mutable std::atomic<uint32_t> blocks { 0 };
    uint32_t lastBlock = 0;
    double lastPosition = 0.0;
    bool justOpened = false, saveSettings = false;
};
} // namespace

std::unique_ptr<wclap_juce::PageExtension> wclap_juce::createPageExtension() { return std::make_unique<Page>(); }

const wclap_juce::PluginInfo& wclap_juce::getPluginInfo()
{
    static const char* const features[] = { CLAP_PLUGIN_FEATURE_AUDIO_EFFECT, CLAP_PLUGIN_FEATURE_FILTER, nullptr };

    static const PluginInfo info {
        "com.tilr.filtr", // the original's bundle id, it has no CLAP
        "FILT-R",
        "Tilr",
        "https://github.com/tiagolr/filtr",
        JucePlugin_VersionString,
        "Filter with cutoff and resonance drawn as patterns, with a sequencer",
        features,
        "/ui/index.html",
        PLUG_WIDTH,
        PLUG_HEIGHT
    };

    return info;
}
