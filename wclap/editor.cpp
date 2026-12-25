/*
    FILT-R's editor as ui.wasm.

    The original editor runs on the original's processor, which never processes audio here. The kit's bridge carries the
    parameters and the states that the host loads. The rest is the glue in this file, once per frame, see sync.h:

      - followModule() brings what only happens when audio is processed: the pattern that plays, the position and the waves
      - sendEdits() finds what the user has edited beside parameters: patterns, the sequencer, the menus' settings

    The exports at the end are called from webclap-ui.js.
*/

#include <emscripten.h>

#include <wclap_juce/editor.h>
#include <wclap_juce/editor_bridge.h>

#include "PluginEditor.h"
#include "PluginProcessor.h"
#include "WebFonts.h"
#include "sync.h"

EM_JS (void, wclap_js_send, (const void* data, int size), {
    const host = Module["webclapHost"];
    if (host && host.send) host.send (HEAPU8.slice (data, data + size));
});

namespace
{
using namespace filtr_sync;

constexpr int numPatterns = numPlayed + PAINT_PATS;

Pattern& patternAt (FILTRAudioProcessor& p, int i) { return i < numPlayed ? *p.getPattern (i) : *p.getPaintPatern (i - numPlayed); }

bool isSame (const PatternContent& a, const PatternContent& b)
{
    return a.clearY == b.clearY && Pattern::comparePoints (a.points, b.points) && Pattern::comparePoints (a.rawpoints, b.rawpoints);
}

/** What the module has, beside parameters. */
struct Known
{
    std::array<PatternContent, numPatterns> patterns;
    Bytes sequencer;
    Settings settings {};
    ViewState view {};

    static Known of (FILTRAudioProcessor& p)
    {
        Known known;
        for (int i = 0; i < numPatterns; ++i)
            known.patterns[(size_t) i] = patternAt (p, i).getContent();
        known.sequencer = writeSequencer (*p.sequencer);
        known.settings = Settings::of (p);
        known.view = ViewState::of (p);
        return known;
    }
};

struct App
{
    std::unique_ptr<juce::ScopedJuceInitialiser_GUI> juce;
    std::unique_ptr<FILTRAudioProcessor> processor;
    std::unique_ptr<juce::webclap::ProcessorBridge> bridge;
    std::unique_ptr<juce::AudioProcessorEditor> editor;
    Known known;
    Status status {};
    int knownQueue = 0, knownResQueue = 0; // the queued patterns that the module knows of
    uint32_t sent = 0;                     // counted like Status::received
    uint32_t edits = 0;                    // counted like PatternHeader::edits
    bool viewReceived = false, statusReceived = false;
    bool outdated = false; // the editor must be made again
    float scale = 1.0f;
    int width = 0, height = 0; // of the editor, without the scale
    juce::Rectangle<int> windowSize;
    double pixelRatio = 1.0, startTime = -1.0;
    double now = 0.0, lastStatus = 0.0; // ms
    double lastAnswer = 0.0;            // the last status, question or time that nothing was queued
    int asked = 0;                      // how often without an answer
};

App* app = nullptr;

void sendToHost (const void* data, size_t size) { wclap_js_send (data, (int) size); }

void sendBytes (uint8_t type, const Bytes& bytes) { app->bridge->sendPluginFrame (type, bytes.data(), bytes.size()); }

//==============================================================================
void reportSize()
{
    app->width = app->editor->getWidth();
    app->height = app->editor->getHeight();

    // With the UI scale
    if (const auto size = app->editor->getPeer()->getBounds().withZeroOrigin(); size != app->windowSize)
    {
        app->windowSize = size;
        app->bridge->sendResize (size.getWidth(), size.getHeight());
    }
}

void createEditor()
{
    auto& p = *app->processor;

    if (app->editor != nullptr)
    {
        // The original's queued messages hold a plain pointer to the editor
        for (int i = 0; i < 100 && juce::webclap::dispatchPendingMessages() > 0; ++i) {}
        p.editorBeingDeleted (app->editor.get()); // as a plugin wrapper does
        app->editor.reset();
    }

    p.saveSettings(); // the editor loads them when it is made
    app->editor.reset (p.createEditorIfNeeded());
    for (int i = numPlayed; i < numPatterns; ++i)
        app->known.patterns[(size_t) i] = patternAt (p, i).getContent(); // rounded by the file, not edited
    app->editor->setResizable (true, true); // with a corner to drag, the page has no window frame
    app->editor->setTopLeftPosition (0, 0);
    app->scale = p.scale;
    juce::webclap::setDesktop (juce::roundToInt ((float) app->editor->getWidth() * p.scale),
                               juce::roundToInt ((float) app->editor->getHeight() * p.scale), app->pixelRatio);

    app->editor->addToDesktop (0);
    app->editor->setVisible (true);
    app->windowSize = {};
    reportSize();
}

void followSize()
{
    if (app->processor->scale != app->scale)
    {
        // JUCE has kept the window's size and changed the editor's. It is the other way round in a plugin
        app->scale = app->processor->scale;
        app->editor->setSize (app->width, app->height);
        app->editor->getPeer()->updateBounds();
    }

    reportSize();
}

//==============================================================================
void receivePattern (std::span<const uint8_t> bytes)
{
    auto& p = *app->processor;
    PatternHeader header {};
    PatternContent content;
    if (! readPattern (p, bytes, header, content, true))
        return;

    if (header.index >= numPlayed)
    {
        if (! app->viewReceived)
            replacePattern (p, header.index, std::move (content));
        return;
    }

    // A page that has just opened makes the sequence itself. It must not take it for the pattern below
    if ((header.isSequence != 0) != isSequence (p, header.index))
        return;

    // Ours is newer: the module hasn't seen our last edit or the knob's last position yet
    auto& known = app->known.patterns[(size_t) header.index];
    if (header.edits != app->edits || (app->editor != nullptr && ! isSame (known, p.getPattern (header.index)->getContent())))
        return;
    const auto isCutoff = header.index == p.pattern->index;
    if (isCutoff || header.index == p.respattern->index)
        if (const auto ours = (double) p.params.getRawParameterValue (isCutoff ? "cutoff" : "res")->load();
            std::abs (ours - header.average) > 0.0001 * std::abs (ours) + 0.000001)
            return;

    replacePattern (p, header.index, std::move (content));
    known = p.getPattern (header.index)->getContent();
}

void receiveFrame (juce::uint8 type, const juce::uint8* payload, size_t size)
{
    auto& p = *app->processor;
    std::span<const uint8_t> bytes (payload, size);

    if (type == kPattern)
    {
        receivePattern (bytes);
    }
    else if (type == kSettings && ! app->viewReceived)
    {
        if (Settings settings {}; take (bytes, &settings))
        {
            settings.applyTo (p);
            app->known.settings = Settings::of (p);
        }
    }
    else if (type == kView && ! app->viewReceived)
    {
        if (ViewState view {}; take (bytes, &view))
        {
            view.applyTo (p);
            p.uimode = Normal;
            if (view.mode != Normal)
                p.setUIMode ((UIMode) view.mode);
            app->viewReceived = true;

            // It came late: the host has only now started the module
            if (app->editor != nullptr)
            {
                app->known.view = ViewState::of (p);
                app->outdated = true;
            }
        }
    }
    else if (type == kStatus)
    {
        app->statusReceived |= take (bytes, &app->status);
        app->lastStatus = app->lastAnswer = app->now;
        app->asked = 0;
    }
    else if (type == kWave)
    {
        uint32_t wave = 0;
        std::array<uint16_t, MAX_PLUG_WIDTH> levels;
        const auto count = juce::jmin (levels.size(), (size - juce::jmin (size, sizeof (wave))) / sizeof (uint16_t));

        if (take (bytes, &wave) && wave <= kMonitor && take (bytes, levels.data(), count))
            std::transform (levels.begin(), levels.begin() + (std::ptrdiff_t) count, getWave (p, wave).begin(), unpackLevel);
    }
    else if (type == kSpectrum)
    {
        for (float sample; take (bytes, &sample);)
        {
            p.bandsFFTBuffer[p.bandsFFTWriteIndex] = sample;
            p.bandsFFTWriteIndex = (p.bandsFFTWriteIndex + 1) % p.bandsFFTBuffer.size();
        }
        p.bandsFFTReady = true;
    }
}

/** The patterns that were clicked. */
void sendQueue()
{
    auto& p = *app->processor;
    if ((p.queuedPattern != 0 && p.queuedPattern != app->knownQueue) || (p.queuedResPattern != 0 && p.queuedResPattern != app->knownResQueue))
    {
        const Queue queue { p.queuedPattern != app->knownQueue ? p.queuedPattern : 0,
                            p.queuedResPattern != app->knownResQueue ? p.queuedResPattern : 0 };
        app->bridge->sendPluginFrame (kQueue, &queue, sizeof (queue));
        app->knownQueue = p.queuedPattern;
        app->knownResQueue = p.queuedResPattern;
        ++app->sent;
    }
}

void askModule()
{
    const Queue question {};
    app->bridge->sendPluginFrame (kQueue, &question, sizeof (question));
    ++app->sent;
}

/** What the module does in its own time. Cutoff and resonance are set as if it had sent them: ours would move the points of the
    pattern that it may still play. */
void switchWithoutModule()
{
    auto& p = *app->processor;
    const auto hasCutoff = p.queuedPattern != 0, hasRes = p.queuedResPattern != 0;
    switchToQueued (p);

    const auto set = [&p] (const char* id, Pattern& pattern)
    {
        juce::webclap::protocol::Writer w (juce::webclap::protocol::param);
        w.u32 (juce::webclap::clapIdFor (*p.params.getParameter (id)));
        w.f64 ((float) pattern.getavgY());
        app->bridge->receive (w.bytes.data(), w.bytes.size());
    };
    if (hasCutoff)
        set ("cutoff", *p.pattern);
    if (hasRes)
        set ("res", *p.respattern);
}

/** The module sends its status several times a second. If it doesn't, neither audio nor timers run in the host, and the module only gets
    to act when a message arrives: the first may tell it that nothing plays, the second lets it change the patterns. */
bool moduleIsAsleep()
{
    auto& p = *app->processor;
    if (p.queuedPattern == 0 && p.queuedResPattern == 0)
    {
        app->lastAnswer = app->now;
        app->asked = 0;
    }
    else if (app->now - app->lastAnswer > 500.0)
    {
        askModule();
        app->lastAnswer = app->now;
        return ++app->asked == 2;
    }
    return false;
}

void followModule()
{
    auto& p = *app->processor;
    const auto& s = app->status;

    // The host doesn't run the module, so nothing plays that a pattern would have to wait for
    const auto isWaiting = p.queuedPattern != 0 || p.queuedResPattern != 0;
    if (! app->statusReceived && isWaiting)
        askModule();
    if (! app->statusReceived || moduleIsAsleep())
    {
        if (isWaiting)
            switchWithoutModule();
        app->knownQueue = app->knownResQueue = 0;
        return;
    }

    if (s.sampleRate > 0.0f && s.sampleRate != (float) p.srate)
    {
        p.setRateAndBufferSizeDetails (s.sampleRate, 512);
        p.srate = s.sampleRate;
        p.ossrate = 2.0 * p.srate; // for the scale of the bands
    }

    p.xenv = s.x;
    p.yenv = s.y;
    p.xenv2 = s.x2;
    p.yenv2 = s.y2;
    p.drawSeek = s.drawSeek != 0;
    p.drawStereo = s.drawStereo != 0;
    p.monpos = s.monitorPosition;
    p.secondsPerBeat = s.secondsPerBeat;
    p.rmsLeft = s.levelLeft;
    p.rmsRight = s.levelRight;

    if (p.playing && s.playing == 0)
        p.onStop();
    p.playing = s.playing != 0;

    // The module hasn't seen our last click yet
    if (s.received != app->sent)
        return;

    if (s.pattern != p.pattern->index || (p.queuedPattern != 0 && s.queued == 0)
        || s.resPattern != p.respattern->index - 12 || (p.queuedResPattern != 0 && s.queuedRes == 0)
        || (p.sequencer->isOpen && s.sequencerIsOpen == 0))
        switchPatterns (p, s.pattern, s.resPattern);

    p.queuedPattern = app->knownQueue = s.queued;
    p.queuedResPattern = app->knownResQueue = s.queuedRes;
}

void sendEdits()
{
    auto& p = *app->processor;
    auto& known = app->known;

    if (const auto settings = Settings::of (p); settings != known.settings)
    {
        known.settings = settings;
        app->bridge->sendPluginFrame (kSettings, &settings, sizeof (settings));
    }

    const auto sendSequencer = [&]
    {
        if (auto sequencer = writeSequencer (*p.sequencer); sequencer != known.sequencer)
        {
            sendBytes (kSequencer, sequencer);
            known.sequencer = std::move (sequencer);
            ++app->sent;
        }
    };

    // A pattern has the sequence only while the module knows that the sequencer is open: it would save the sequence as the pattern
    if (p.sequencer->isOpen)
        sendSequencer();

    // Without the module's paint patterns ours are the defaults, which must not replace them
    for (int i = 0; i < (app->viewReceived ? numPatterns : numPlayed); ++i)
    {
        auto& pattern = patternAt (p, i);
        if (auto content = pattern.getContent(); ! isSame (content, known.patterns[(size_t) i]))
        {
            sendBytes (kPattern, writePattern (pattern.index, content));
            known.patterns[(size_t) i] = std::move (content);
            ++app->edits;
        }
    }

    if (! p.sequencer->isOpen)
        sendSequencer();

    sendQueue();

    if (const auto view = ViewState::of (p); app->viewReceived && view != known.view)
    {
        known.view = view;
        app->bridge->sendPluginFrame (kView, &view, sizeof (view));
    }
}

/** What the original does when it plays, after a parameter has changed: tension, times, what a trigger mode switches off. An edited
    pattern sets the cutoff or resonance, and those two move the points. The module moves its own then, so that isn't an edit, unless
    the module is silent. */
void applyParameters()
{
    auto& p = *app->processor;
    p.onSlider();
    p.cutoffDirtyCooldown = p.resDirtyCooldown = 0; // counts blocks, for hosts that report the parameter late
    if (app->now - juce::jmax (app->startTime, app->lastStatus) > 500.0)
        return;
    for (int i = 0; i < numPlayed; ++i)
        app->known.patterns[(size_t) i] = patternAt (p, i).getContent();
}

/** The points belong to the module's cutoff and resonance already, or follow in a frame of their own. */
void assumeParametersApplied()
{
    auto& p = *app->processor;
    p.lcutoff = (double) p.params.getRawParameterValue ("cutoff")->load();
    p.lres = (double) p.params.getRawParameterValue ("res")->load();
}
} // namespace

extern "C"
{
EMSCRIPTEN_KEEPALIVE void wclap_ui_set_screen (int width, int height)
{
    juce::webclap::setScreenSize (width, height);
}

EMSCRIPTEN_KEEPALIVE int wclap_ui_init (double pixelRatio)
{
    if (app != nullptr)
        return 1;

    app = new App();
    app->pixelRatio = pixelRatio;

    juce::webclap::registerFont (WebFonts::DejaVuSans_ttf, (size_t) WebFonts::DejaVuSans_ttfSize, true);
    juce::webclap::registerFont (WebFonts::DejaVuSansBold_ttf, (size_t) WebFonts::DejaVuSansBold_ttfSize);
    juce::webclap::setDesktop (16, 16, pixelRatio);

    app->juce = std::make_unique<juce::ScopedJuceInitialiser_GUI>();
    app->processor = std::make_unique<FILTRAudioProcessor>();
    app->processor->setRateAndBufferSizeDetails (48000.0, 512);
    app->processor->prepareToPlay (48000.0, 512); // makes the filters, which onSlider() needs
    app->bridge = std::make_unique<juce::webclap::ProcessorBridge> (*app->processor, sendToHost);
    app->bridge->onRemoteValue = [cutoff = juce::webclap::clapIdFor (*app->processor->params.getParameter ("cutoff")),
                                  res = juce::webclap::clapIdFor (*app->processor->params.getParameter ("res"))] (juce::uint32 id, double)
    {
        if (id == cutoff || id == res)
            assumeParametersApplied();
    };
    app->bridge->onRemoteState = []
    {
        assumeParametersApplied();
        app->processor->cutoffDirty = app->processor->resDirty = false;
        app->known = Known::of (*app->processor);
    };
    app->bridge->onPluginFrame = receiveFrame;
    app->bridge->sendHello();
    return 1;
}

/** Returns the number of dirty rectangles to copy to the canvas. */
EMSCRIPTEN_KEEPALIVE int wclap_ui_frame (double timeMs)
{
    if (app == nullptr)
        return 0;

    app->now = timeMs;
    if (app->startTime < 0)
        app->startTime = timeMs;

    // Without an answer from the module after a second, it shows the defaults
    if (app->editor == nullptr)
    {
        if ((app->bridge->getSnapshotsReceived() > 0 && app->viewReceived) || timeMs - app->startTime > 1000.0)
        {
            app->known = Known::of (*app->processor);
            app->known.sequencer.clear(); // the module may still have it open from the page before: it gets ours
            createEditor();
        }
    }
    else if (std::exchange (app->outdated, false))
    {
        createEditor();
    }

    if (app->editor != nullptr)
    {
        sendQueue(); // a click since the last frame, or followModule() would take it for one that the module has dealt with
        followModule();
    }

    const auto changed = juce::webclap::tick (timeMs);

    if (app->editor != nullptr)
    {
        followSize();
        sendEdits();
        applyParameters();
    }

    app->bridge->flush();
    return changed ? (int) juce::webclap::getDirtyRects().size() : 0;
}

EMSCRIPTEN_KEEPALIVE void wclap_ui_set_desktop (int width, int height, double pixelRatio)
{
    if (app != nullptr)
        app->pixelRatio = pixelRatio;

    juce::webclap::setDesktop (width, height, pixelRatio);
}

EMSCRIPTEN_KEEPALIVE const uint8_t* wclap_ui_framebuffer() { return juce::webclap::getFramebuffer(); }
EMSCRIPTEN_KEEPALIVE int wclap_ui_framebuffer_width()      { return juce::webclap::getFramebufferWidth(); }
EMSCRIPTEN_KEEPALIVE int wclap_ui_framebuffer_height()     { return juce::webclap::getFramebufferHeight(); }

/** x, y, width, height per rectangle, physical pixels. */
EMSCRIPTEN_KEEPALIVE const int* wclap_ui_dirty_rects()
{
    return reinterpret_cast<const int*> (juce::webclap::getDirtyRects().data());
}

EMSCRIPTEN_KEEPALIVE void wclap_ui_mouse (int type, float x, float y, int buttons, int modifiers)
{
    juce::webclap::mouse ((juce::webclap::MouseEventType) type, x, y, buttons, modifiers);
}

EMSCRIPTEN_KEEPALIVE int wclap_ui_wheel (float x, float y, float deltaX, float deltaY, int isSmooth, int modifiers)
{
    return juce::webclap::wheel (x, y, deltaX, deltaY, isSmooth != 0, modifiers) ? 1 : 0;
}

EMSCRIPTEN_KEEPALIVE int wclap_ui_key (int isDown, int keyCode, int textCharacter, int modifiers)
{
    return juce::webclap::key (isDown != 0, keyCode, (juce::juce_wchar) textCharacter, modifiers) ? 1 : 0;
}

EMSCRIPTEN_KEEPALIVE void wclap_ui_focus (int hasFocus) { juce::webclap::focus (hasFocus != 0); }

EMSCRIPTEN_KEEPALIVE void wclap_ui_clipboard (const char* utf8)
{
    juce::webclap::setClipboardText (juce::String::fromUTF8 (utf8));
}

/** A protocol frame from the DSP side (relayed by the host). */
EMSCRIPTEN_KEEPALIVE void wclap_ui_receive (const uint8_t* data, int size)
{
    if (app == nullptr)
        return;

    const auto queued = app->processor->queuedPattern, queuedRes = app->processor->queuedResPattern;
    app->bridge->receive (data, (size_t) size);

    // The module has queued the pattern of a changed parameter or a loaded state itself
    if (app->processor->queuedPattern != queued)
        app->knownQueue = app->processor->queuedPattern;
    if (app->processor->queuedResPattern != queuedRes)
        app->knownResQueue = app->processor->queuedResPattern;
}

/** Parameter list as JSON, for test hosts that have no DSP module to ask. Not part of the protocol. */
EMSCRIPTEN_KEEPALIVE const char* wclap_ui_describe()
{
    static std::string json;

    if (app == nullptr)
        return "[]";

    juce::Array<juce::var> list;

    for (auto* parameter : app->processor->getParameters())
    {
        auto* object = new juce::DynamicObject();
        object->setProperty ("id", (juce::int64) juce::webclap::ProcessorBridge::clapIdFor (*parameter));
        object->setProperty ("name", parameter->getName (64));
        object->setProperty ("value", parameter->getValue());
        object->setProperty ("text", parameter->getCurrentValueAsText());
        list.add (juce::var (object));
    }

    json = juce::JSON::toString (juce::var (list), true).toStdString();
    return json.c_str();
}

/** Display text for a normalised value, for the same test hosts. */
EMSCRIPTEN_KEEPALIVE const char* wclap_ui_value_text (uint32_t clapId, double value)
{
    static std::string text;

    if (app == nullptr)
        return "";

    if (auto* parameter = app->bridge->findParameter (clapId))
        text = parameter->getText ((float) value, 32).toStdString();
    else
        text.clear();

    return text.c_str();
}
}
