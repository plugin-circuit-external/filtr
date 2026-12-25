/*
    What the editor (ui.wasm) and the engine (module.wasm) exchange beside parameters and whole states. Both sides hold a
    complete FILTRAudioProcessor. The editor's never plays: it is what the editor edits and shows.

        pattern    both           PatternHeader, its points, its points from before the average was changed. To the module whenever
                                  one is edited, so that it is heard at once. Back the paint tool's when a page opens, and the
                                  others when it opens and whenever a change of cutoff or resonance has moved their points
        sequencer  UI -> module   SequencerHeader, the points of the pattern below it, the cells
        settings   both           Settings: what the state has beside parameters and patterns, and the monitors. Back once, when a
                                  page opens
        queue      UI -> module   Queue: patterns that were clicked. The module changes to them, at once or in time. Or the question
                                  whether it still waits, when it hasn't answered
        view       both           ViewState: sizes and what is shown. Back once, when a page opens, as the last of what it gets then
        status     module -> UI   Status
        wave       module -> UI   u32 Display, one u16 per pixel
        spectrum   module -> UI   f32 samples for the band display, the new ones
*/

#pragma once

#include "PluginProcessor.h"

#include <wclap_juce/protocol.h>

#include <span>

namespace filtr_sync
{
enum Frame : uint8_t
{
    kPattern = juce::webclap::protocol::firstPluginType,
    kSequencer,
    kSettings,
    kQueue,
    kView,
    kStatus,
    kWave,
    kSpectrum
};

using Bytes = std::vector<uint8_t>;

template <typename T>
void put (Bytes& bytes, std::span<const T> values)
{
    static_assert (std::is_trivially_copyable_v<T>);
    const auto* data = reinterpret_cast<const uint8_t*> (values.data());
    bytes.insert (bytes.end(), data, data + values.size_bytes());
}

template <typename T>
void put (Bytes& bytes, const T& value) { put (bytes, std::span<const T> (&value, 1)); }

/** Reads one value, or as many as asked for. False if there are fewer. */
template <typename T>
bool take (std::span<const uint8_t>& bytes, T* values, size_t count = 1)
{
    if (bytes.size() / sizeof (T) < count)
        return false;
    if (count > 0)
        std::memcpy (values, bytes.data(), count * sizeof (T));
    bytes = bytes.subspan (count * sizeof (T));
    return true;
}

//==============================================================================
struct Point
{
    double x, y, tension;
    int64_t type;
};

inline void putPoints (Bytes& bytes, const std::vector<PPoint>& points)
{
    for (const auto& p : points)
        put (bytes, Point { p.x, p.y, p.tension, p.type });
}

/** Main thread. Points that only move keep their ids, by which the editor knows the one that is dragged. New ids start far above
    the ones the patterns give to points of their own. */
inline std::vector<PPoint> makePoints (const std::vector<Point>& points, const std::vector<PPoint>& before = {})
{
    static uint64_t id = uint64_t (1) << 32;
    const auto keepIds = before.size() == points.size();
    std::vector<PPoint> result;
    result.reserve (points.size());
    for (const auto& p : points)
        result.push_back ({ keepIds ? before[result.size()].id : ++id, p.x, p.y, p.tension, juce::jlimit (0, (int) HalfSine, (int) p.type) });
    return result;
}

constexpr int numPlayed = 24; // the patterns for the cutoff, then those for the resonance. The paint tool's come after them

struct PatternHeader
{
    double clearY;
    double average;  // the cutoff or resonance that the module's points belong to
    int32_t index;   // as in the pattern itself
    uint32_t edits;  // from the module: how many patterns it has got from this page
    uint32_t numPoints, numRaw;
    int32_t isSequence; // from the module: the sequencer is open and these are its points
    int32_t unused;
};

/** While the sequencer is open its pattern plays the sequence. */
inline bool isSequence (const FILTRAudioProcessor& p, int index) { return p.sequencer->isOpen && p.sequencer->patternIdx == index; }

inline Bytes writePattern (int index, const PatternContent& content, double average = 0.0, uint32_t edits = 0, bool isSequence = false)
{
    Bytes bytes;
    put (bytes, PatternHeader { content.clearY, average, index, edits, (uint32_t) content.points.size(), (uint32_t) content.rawpoints.size(),
        isSequence, 0 });
    putPoints (bytes, content.points);
    putPoints (bytes, content.rawpoints);
    return bytes;
}

inline Pattern* findPattern (FILTRAudioProcessor& p, int index)
{
    return index >= 0 && index < numPlayed                                    ? p.getPattern (index)
         : index >= PAINT_PATS_IDX && index < PAINT_PATS_IDX + PAINT_PATS ? p.getPaintPatern (index - PAINT_PATS_IDX)
                                                                            : nullptr;
}

/** False if the frame is damaged. Only the editor keeps the ids: in the module the audio thread may be replacing the points, when a
    note changes the pattern while the sequencer is open. */
inline bool readPattern (FILTRAudioProcessor& p, std::span<const uint8_t> bytes, PatternHeader& header, PatternContent& content, bool keepIds)
{
    if (! take (bytes, &header) || findPattern (p, header.index) == nullptr
        || header.numPoints > bytes.size() / sizeof (Point) || header.numRaw > bytes.size() / sizeof (Point))
        return false;
    std::vector<Point> points (header.numPoints), raw (header.numRaw);
    if (! take (bytes, points.data(), points.size()) || ! take (bytes, raw.data(), raw.size()))
        return false;

    content = { keepIds ? makePoints (points, findPattern (p, header.index)->points) : makePoints (points), {}, header.clearY };
    content.rawpoints = makePoints (raw, content.points);
    return true;
}

/** Main thread. */
inline void replacePattern (FILTRAudioProcessor& p, int index, PatternContent content)
{
    auto& pattern = *findPattern (p, index);
    const auto value = [&p] (const char* id) { return (double) p.params.getRawParameterValue (id)->load(); };
    pattern.setContent (std::move (content));
    pattern.setTension (value ("tension"), value ("tensionatk"), value ("tensionrel"), p.dualTension);
    pattern.buildSegments();
}

/** What processBlock does when it is time for the queued patterns, 0 to 11. */
inline void switchPatterns (FILTRAudioProcessor& p, int index, int resIndex)
{
    if (p.sequencer->isOpen)
    {
        p.sequencer->close();
        p.setUIMode (Normal);
    }

    p.pattern = p.getPattern (juce::jlimit (0, 11, index));
    p.respattern = p.getPattern (12 + juce::jlimit (0, 11, resIndex));
    p.viewPattern = p.resonanceEditMode ? p.respattern : p.pattern;
    p.viewSubPattern = p.resonanceEditMode ? p.pattern : p.respattern;
    p.onTensionChange();
    p.sendChangeMessage();
}

/** The same for a processor that isn't playing. Cutoff and resonance have to follow. */
inline void switchToQueued (FILTRAudioProcessor& p)
{
    if (p.queuedPattern == 0 && p.queuedResPattern == 0)
        return;

    switchPatterns (p, p.queuedPattern != 0 ? p.queuedPattern - 1 : p.pattern->index,
                    p.queuedResPattern != 0 ? p.queuedResPattern - 1 : p.respattern->index - 12);
    p.queuedPattern = p.queuedResPattern = 0;
}

//==============================================================================
/** While the sequencer is open the pattern plays the sequence, and the state has the points from before. */
struct SequencerHeader
{
    int32_t isOpen, pattern;
    uint32_t numPoints, numCells;
};

struct PlainCell
{
    double minx, maxx, miny, maxy, tenatt, tenrel, skew;
    int32_t shape, lshape, ptool, invertx;
};

inline Bytes writeSequencer (const Sequencer& sequencer)
{
    Bytes bytes;
    const auto points = sequencer.isOpen ? sequencer.backup : std::vector<PPoint>();
    put (bytes, SequencerHeader { sequencer.isOpen, sequencer.isOpen ? sequencer.patternIdx : -1, (uint32_t) points.size(), (uint32_t) sequencer.cells.size() });
    putPoints (bytes, points);
    for (const auto& c : sequencer.cells)
        put (bytes, PlainCell { c.minx, c.maxx, c.miny, c.maxy, c.tenatt, c.tenrel, c.skew, c.shape, c.lshape, c.ptool, c.invertx });
    return bytes;
}

/** On the engine's side, main thread. */
inline bool readSequencer (FILTRAudioProcessor& p, std::span<const uint8_t> bytes)
{
    SequencerHeader header {};
    if (! take (bytes, &header) || header.numPoints > bytes.size() / sizeof (Point) || header.numCells > bytes.size() / sizeof (PlainCell))
        return false;
    std::vector<Point> points (header.numPoints);
    std::vector<PlainCell> plain (header.numCells);
    if (! take (bytes, points.data(), points.size()) || ! take (bytes, plain.data(), plain.size()))
        return false;

    auto& sequencer = *p.sequencer;
    sequencer.cells.clear();
    for (const auto& c : plain)
        sequencer.cells.push_back ({ (CellShape) juce::jlimit (0, (int) SSine, (int) c.shape), (CellShape) juce::jlimit (0, (int) SSine, (int) c.lshape),
            juce::jlimit (0, PAINT_PATS - 1, (int) c.ptool), c.invertx != 0, c.minx, c.maxx, c.miny, c.maxy, c.tenatt, c.tenrel, c.skew });

    auto backup = makePoints (points);
    const auto isOpen = header.isOpen != 0 && juce::isPositiveAndBelow (header.pattern, numPlayed);
    if (isOpen != sequencer.isOpen || (isOpen && (sequencer.patternIdx != header.pattern || sequencer.backup.size() != backup.size()
            || ! std::equal (backup.begin(), backup.end(), sequencer.backup.begin(), [] (const auto& a, const auto& b)
               { return a.x == b.x && a.y == b.y && a.tension == b.tension && a.type == b.type; }))))
    {
        // The audio thread reads these when a note changes the pattern. Only for a click on Seq or Apply, and only for a swap.
        const juce::ScopedLock lock (p.getCallbackLock());
        sequencer.backup.swap (backup);
        sequencer.patternIdx = isOpen ? header.pattern : -1;
        sequencer.isOpen = isOpen;
        if (isOpen)
            p.resonanceEditMode = header.pattern >= 12; // by which it finds its pattern when it closes
    }
    return true;
}

//==============================================================================
/** Every setting of the state that isn't a parameter, by the state's names, and the monitors. */
struct Settings
{
    int32_t currentProgram, alwaysPlaying, dualSmooth, dualTension, triggerChn, triggerResChn, midiTriggerChn, useMonitor, useSidechain,
        outputCC, outputCCChan, outputCV, outputATMIDI, bipolarCC, paintTool, paintPage, pointMode, audioIgnoreHitsWhilePlaying,
        linkSeqToGrid, cutenvMonitor, cutenvSidechain, cutenvAutoRel, resenvMonitor, resenvSidechain, resenvAutoRel;

    static Settings of (const FILTRAudioProcessor& p)
    {
        return { p.currentProgram, p.alwaysPlaying, p.dualSmooth, p.dualTension, p.triggerChn, p.triggerResChn, p.midiTriggerChn,
            p.useMonitor, p.useSidechain, p.outputCC, p.outputCCChan, p.outputCV, p.outputATMIDI, p.bipolarCC, p.paintTool, p.paintPage,
            p.pointMode, p.audioIgnoreHitsWhilePlaying, p.linkSeqToGrid, p.cutenvMonitor, p.cutenvSidechain, p.cutenvAutoRel,
            p.resenvMonitor, p.resenvSidechain, p.resenvAutoRel };
    }

    /** Main thread, as the editor's menus and buttons do it. */
    void applyTo (FILTRAudioProcessor& p) const
    {
        p.currentProgram = juce::jlimit (-1, p.getNumPrograms() - 1, (int) currentProgram);
        p.alwaysPlaying = alwaysPlaying != 0;
        p.dualSmooth = dualSmooth != 0;
        p.triggerChn = juce::jlimit (-1, 16, (int) triggerChn);
        p.triggerResChn = juce::jlimit (-1, 16, (int) triggerResChn);
        p.midiTriggerChn = juce::jlimit (-1, 16, (int) midiTriggerChn);
        p.useMonitor = useMonitor != 0;
        p.useSidechain = useSidechain != 0;
        p.outputCC = juce::jlimit (0, 128, (int) outputCC);
        p.outputCCChan = juce::jlimit (0, 15, (int) outputCCChan);
        p.outputCV = outputCV != 0;
        p.outputATMIDI = juce::jlimit (0, 128, (int) outputATMIDI);
        p.bipolarCC = bipolarCC != 0;
        p.paintTool = juce::jlimit (0, PAINT_PATS - 1, (int) paintTool);
        p.paintPage = juce::jlimit (0, PAINT_PATS / 8 - 1, (int) paintPage);
        p.pointMode = juce::jlimit (0, (int) HalfSine, (int) pointMode);
        p.audioIgnoreHitsWhilePlaying = audioIgnoreHitsWhilePlaying != 0;
        p.linkSeqToGrid = linkSeqToGrid != 0;
        p.cutenvMonitor = cutenvMonitor != 0;
        p.cutenvSidechain = cutenvSidechain != 0;
        p.resenvMonitor = resenvMonitor != 0;
        p.resenvSidechain = resenvSidechain != 0;

        if (p.cutenvAutoRel != (cutenvAutoRel != 0) || p.resenvAutoRel != (resenvAutoRel != 0))
        {
            p.cutenvAutoRel = cutenvAutoRel != 0;
            p.resenvAutoRel = resenvAutoRel != 0;
            p.parameterValueChanged (0, 0.0f); // has the next block call onSlider()
        }

        if (p.dualTension != (dualTension != 0))
        {
            p.dualTension = dualTension != 0;
            p.onTensionChange();
        }
    }

    bool operator== (const Settings&) const = default;
};

//==============================================================================
/** 1 to 12, 0 for none. Both 0: the page has heard nothing for a while, and its patterns still wait. */
struct Queue
{
    int32_t cutoff, resonance;
};

/** What an editor that is opened again looks like, and which displays it wants. */
struct ViewState
{
    int32_t waveWidth, monitorWidth; // pixels
    int32_t mode, showBands, showAudioKnobs, showEnvelopeKnobs, resonanceEditMode;
    int32_t width, height;
    float scale;

    static ViewState of (const FILTRAudioProcessor& p)
    {
        return { p.viewW, p.monW, p.sequencer->isOpen ? Seq : p.uimode, p.showBandsEditor, p.showAudioKnobs, p.showEnvelopeKnobs,
            p.resonanceEditMode, p.plugWidth, p.plugHeight, p.scale };
    }

    void applyTo (FILTRAudioProcessor& p) const
    {
        // One less than the arrays have: the envelope's last position is the width itself
        p.viewW = juce::jlimit (1, MAX_PLUG_WIDTH - 1, (int) waveWidth);
        p.monW = juce::jlimit (1, MAX_PLUG_WIDTH - 1, (int) monitorWidth);
        p.uimode = (UIMode) juce::jlimit (0, (int) Seq, (int) mode);
        p.showBandsEditor = showBands != 0;
        p.showAudioKnobs = showAudioKnobs != 0;
        p.showEnvelopeKnobs = showEnvelopeKnobs != 0;
        p.resonanceEditMode = resonanceEditMode != 0;
        p.plugWidth = juce::jlimit (PLUG_WIDTH, MAX_PLUG_WIDTH, (int) width);
        p.plugHeight = juce::jlimit (PLUG_HEIGHT, MAX_PLUG_HEIGHT, (int) height);
        p.scale = juce::jlimit (1.0f, 2.0f, scale);
    }

    bool operator== (const ViewState&) const = default;
};

/** All in 32 bits: no gaps, so that it can be compared. */
struct Status
{
    uint32_t received;         // how many pattern clicks and sequencer frames the module has seen from this page
    int32_t pattern, resPattern;    // 0 to 11
    int32_t queued, queuedRes;      // 1 to 12, 0 for none
    int32_t sequencerIsOpen, playing, drawSeek, drawStereo;
    float x, y, x2, y2, monitorPosition, secondsPerBeat, sampleRate, levelLeft, levelRight;

    bool operator== (const Status&) const = default;
};

//==============================================================================
enum Display : uint32_t
{
    kBefore,
    kAfter,
    kMonitor
};

inline std::vector<double>& getWave (FILTRAudioProcessor& p, uint32_t wave)
{
    return wave == kBefore ? p.preSamples : wave == kAfter ? p.postSamples : p.monSamples;
}

/** The editor shows 0 to 1. The monitor marks hits by adding 10, which is the top bit here. */
inline uint16_t packLevel (double level)
{
    const auto hit = level >= 10.0;
    return (uint16_t) (juce::roundToInt (juce::jlimit (0.0, 1.0, hit ? level - 10.0 : level) * 32767.0) | (hit ? 0x8000 : 0));
}

inline double unpackLevel (uint16_t level) { return (level & 0x7fff) / 32767.0 + ((level & 0x8000) != 0 ? 10.0 : 0.0); }
} // namespace filtr_sync
