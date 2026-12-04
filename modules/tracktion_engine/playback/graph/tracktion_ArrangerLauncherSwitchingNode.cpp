/*
    ,--.                     ,--.     ,--.  ,--.
  ,-'  '-.,--.--.,--,--.,---.|  |,-.,-'  '-.`--' ,---. ,--,--,      Copyright 2024
  '-.  .-'|  .--' ,-.  | .--'|     /'-.  .-',--.| .-. ||      \   Tracktion Software
    |  |  |  |  \ '-'  \ `--.|  \  \  |  |  |  |' '-' '|  ||  |       Corporation
    `---' `--'   `--`--'`---'`--'`--' `---' `--' `---' `--''--'    www.tracktion.com

    Tracktion Engine uses a GPL/commercial licence - see LICENCE.md for details.
*/

#include "tracktion_MidiNodeHelpers.h"

namespace tracktion::inline engine {

//==============================================================================
//==============================================================================
ArrangerLauncherSwitchingNode::ArrangerLauncherSwitchingNode (ProcessState& ps,
                                                              AudioTrack& at,
                                                              std::unique_ptr<Node> arrangerNode_,
                                                              std::vector<std::unique_ptr<SlotControlNode>> launcherNodes_)
    : TracktionEngineNode (ps),
      track (at),
      arrangerNode (std::move (arrangerNode_)),
      launcherNodes (std::move (launcherNodes_))
{
    assert (arrangerNode || ! launcherNodes.empty());
    setOptimisations ({ tracktion::graph::ClearBuffers::yes,
                        tracktion::graph::AllocateAudioBuffer::yes });

    launcherNodesCopy.reserve (launcherNodes.size());
    std::transform (launcherNodes.begin(), launcherNodes.end(), std::back_inserter (launcherNodesCopy),
        [] (auto& n) { return n.get(); });
    assert (launcherNodesCopy.size() == launcherNodes.size());
    assert (! contains_v (launcherNodesCopy, nullptr));
}

//==============================================================================
tracktion::graph::NodeProperties ArrangerLauncherSwitchingNode::getNodeProperties()
{
    constexpr size_t seed = 7653239033668669842; // std::hash<std::string_view>{} ("ArrangerLauncherSwitchingNode"sv)
    NodeProperties props = { .nodeID = hash (seed, track->itemID) };

    std::vector<Node*> nodes;
    for (auto n : getDirectInputNodes())    nodes.push_back (n);
    for (auto n : getInternalNodes())       nodes.push_back (n);

    for (auto n : nodes)
    {
        auto nodeProps = n->getNodeProperties();
        assert (nodeProps.nodeID != 0);
        props.hasAudio = props.hasAudio || nodeProps.hasAudio;
        props.hasMidi = props.hasMidi || nodeProps.hasMidi;
        props.numberOfChannels = std::max (props.numberOfChannels, nodeProps.numberOfChannels);
        props.latencyNumSamples = std::max (props.latencyNumSamples, nodeProps.latencyNumSamples);
        hash_combine (props.nodeID, nodeProps.nodeID);
    }

    return props;
}

std::vector<tracktion::graph::Node*> ArrangerLauncherSwitchingNode::getDirectInputNodes()
{
    std::vector<tracktion::graph::Node*> nodes;

    if (arrangerNode)
        nodes.push_back (arrangerNode.get());

    return nodes;
}

std::vector<Node*> ArrangerLauncherSwitchingNode::getInternalNodes()
{
    std::vector<tracktion::graph::Node*> nodes;

    for (auto& n : launcherNodes)
        nodes.push_back (static_cast<Node*> (n.get()));

    return nodes;
}

void ArrangerLauncherSwitchingNode::prepareToPlay (const PlaybackInitialisationInfo& info)
{
    const auto props = getNodeProperties();
    const int numChannels = props.numberOfChannels;

    if (auto oldGraph = info.nodeGraphToReplace)
    {
        if (auto oldNode = findNodeWithID<ArrangerLauncherSwitchingNode> (*oldGraph, props.nodeID))
        {
            if (oldNode->launcherSampleFader && oldNode->launcherSampleFader->getNumChannels() == static_cast<size_t> (numChannels))
               launcherSampleFader = oldNode->launcherSampleFader;

            if (oldNode->arrangerSampleFader && oldNode->arrangerSampleFader->getNumChannels() == static_cast<size_t> (numChannels))
                arrangerSampleFader = oldNode->arrangerSampleFader;

            if (oldNode->arrangerActiveNoteList)
                arrangerActiveNoteList = oldNode->arrangerActiveNoteList;

            if (oldNode->activeNode)
                activeNode = oldNode->activeNode;

            midiSourceID = oldNode->midiSourceID;
        }
    }

    if (! launcherSampleFader)
        launcherSampleFader = std::make_shared<SampleFader> (numChannels);

    if (! arrangerSampleFader)
        arrangerSampleFader = std::make_shared<SampleFader> (numChannels);

    if (! arrangerActiveNoteList)
        arrangerActiveNoteList = std::make_shared<ActiveNoteList>();

    if (! activeNode)
        activeNode = std::make_shared<std::atomic<ArrangerLauncherSwitchingNode*>> (this);

    for (auto& launcherNode : launcherNodes)
        launcherNode->initialise (info);
}

bool ArrangerLauncherSwitchingNode::isReadyToProcess()
{
    return ! arrangerNode || arrangerNode->hasProcessed();
}

void ArrangerLauncherSwitchingNode::prefetchBlock (juce::Range<int64_t> referenceSampleRange)
{
    for (auto& launcherNode : launcherNodes)
        launcherNode->prepareForNextBlock (referenceSampleRange);
}

void ArrangerLauncherSwitchingNode::process (ProcessContext& pc)
{
    activeNode->store (this, std::memory_order_release);

    auto destAudioView = pc.buffers.audio;
    assert (destAudioView.getNumChannels() == launcherSampleFader->getNumChannels());

    // Logic for determining what slots/arranger to play
    // - Iterate the slots to see if any are playing or are queued to play this block
    // - If they are playing, only play the slots and skip the arranger
    // - If a slot is queued, and its start position is within this block:
    //      - Play the slot
    //      - If the playSlotClips prop is false, play the arranger, but fade out at the slot start position
    // - If no slots are playing or queued AND the playSlotClips prop is false
    //      - Play the arranger
    //      - If we've just started playing the arranger, fade out the last slot samples and fade in the arranger
    const auto editBeatRange = getEditBeatRange();
    // N.B. the sync *range start* is this block's first beat (getSyncPoint() is the range end, i.e. the
    // next block, which put every queued start/stop one block late relative to the arranger's MIDI)
    const auto slotStatus = getSlotsStatus (launcherNodes,
                                            editBeatRange,
                                            getProcessState().getSyncRange().start.monotonicBeat);
    // The switch is decided here, on the audio thread: a slot that plays through this block mutes the
    // arranger even while playSlotClips is still false (the BackToArrangerUpdateTimer only latches it
    // up to 100 ms later, and until then both used to play). When the last playing slot stops inside
    // this block, the arranger resumes from that position (see processArranger).
    const auto playArranger = ! track->playSlotClips.get() && ! slotStatus.anyClipsPlayingThroughBlock;

    launcherSampleFader->apply (destAudioView, SampleFader::FadeType::fadeOut);
    arrangerSampleFader->apply (destAudioView, SampleFader::FadeType::fadeOut);

    // If the arranger stops being processed (playSlotClips was set, e.g. by an immediate
    // launch or the BackToArrangerUpdateTimer), release any notes it left sounding.
    // Otherwise held arranger notes hang under the launcher on sustaining instruments.
    if (wasPlayingArranger && ! playArranger)
        MidiNodeHelpers::createNoteOffs (*arrangerActiveNoteList,
                                         pc.buffers.midi,
                                         midiSourceID,
                                         0.0,
                                         getPlayHead().isPlaying());

    wasPlayingArranger = playArranger;

    processLauncher (pc, slotStatus);

     if (playArranger)
        processArranger (pc, slotStatus);
}

//==============================================================================
void ArrangerLauncherSwitchingNode::processLauncher (ProcessContext& pc, const SlotClipStatus& slotStatus)
{
    auto destAudioView = pc.buffers.audio;
    const auto numFrames = destAudioView.getNumFrames();
    const auto editBeatRange = getEditBeatRange();

    if (! launcherNodes.empty())
    {
        sortPlayingOrQueuedClipsFirst();

        if (slotStatus.anyClipsPlaying || slotStatus.anyClipsQueued)
        {
            for (auto& launcherNode : launcherNodes)
            {
                using enum LaunchHandle::PlayState;
                using enum LaunchHandle::QueueState;
                const auto& lh = launcherNode->getLaunchHandle();
                const bool slotWasPlaying = lh.getPlayingStatus() == playing;
                const bool slotWasQueued = lh.getQueuedStatus() == playQueued;

                if (! (slotWasPlaying || slotWasQueued))
                    continue;

                launcherNode->Node::process (pc.numSamples, pc.referenceSampleRange);

                const bool slotIsPlaying = lh.getPlayingStatus() == playing;
                auto sourceBuffers = launcherNode->getProcessedOutput();
                const auto numSourceChannels = sourceBuffers.audio.getNumChannels();

                // We can add the whole block here as if the slot is stopped, part of the buffer will just be silent
                choc::buffer::add (destAudioView.getFirstChannels (numSourceChannels), sourceBuffers.audio);
                pc.buffers.midi.mergeFrom (sourceBuffers.midi);

                if (slotWasPlaying && ! slotIsPlaying)
                {
                    // Ramp out last 10 samples
                    const auto endFrame = beatToSamplePosition (slotStatus.beatsUntilQueuedStopTrimmedToBlock,
                                                                editBeatRange.getLength(), numFrames);
                    launcherSampleFader->trigger (10);
                    launcherSampleFader->applyAt (destAudioView,  endFrame, SampleFader::FadeType::fadeOut);
                }
            }
        }
    }

    launcherSampleFader->push (destAudioView);
}

void ArrangerLauncherSwitchingNode::processArranger (ProcessContext& pc, const SlotClipStatus& slotStatus)
{
    if (! arrangerNode)
        return;

    auto destAudioView = pc.buffers.audio;
    const auto editBeatRange = getEditBeatRange();
    const auto numFrames = destAudioView.getNumFrames();

    auto sourceBuffers = arrangerNode->getProcessedOutput();
    const auto numSourceChannels = sourceBuffers.audio.getNumChannels();

    if (slotStatus.beatsUntilQueuedStartTrimmedToBlock)
    {
        // Arranger about to stop so only use some of the buffer and trigger fade out
        const auto endFrame = beatToSamplePosition (slotStatus.beatsUntilQueuedStartTrimmedToBlock,
                                                    editBeatRange.getLength(), numFrames);

        if (numSourceChannels > 0)
        {
            auto destSubView = destAudioView.getFirstChannels (numSourceChannels).getStart (endFrame);
            auto sourceSubView = sourceBuffers.audio.getStart (endFrame);
            arrangerSampleFader->trigger (10);

            if (sourceSubView.getNumFrames() > 0)
            {
                arrangerSampleFader->push (sourceSubView);

                choc::buffer::add (destSubView, sourceSubView);
                launcherSampleFader->applyAt (destAudioView,  endFrame, SampleFader::FadeType::fadeOut);
            }
        }

        // N.B. MIDI must be handled even when the arranger has no audio channels (e.g. a MIDI
        // track whose instrument comes after this node), or its notes are never released
        const auto endTime = TimePosition::fromSamples (endFrame, getSampleRate());

        if (sourceBuffers.midi.isNotEmpty())
        {
            pc.buffers.midi.isAllNotesOff = sourceBuffers.midi.isAllNotesOff;

            for (auto& m : sourceBuffers.midi)
            {
                if (m.getTimeStamp() >= endTime.inSeconds()) // the slot owns its start position
                    continue;

                pc.buffers.midi.add (m);

                if (m.isNoteOn())
                    arrangerActiveNoteList->startNote (m.getChannel(), m.getNoteNumber());
                else if (m.isNoteOff())
                    arrangerActiveNoteList->clearNote (m.getChannel(), m.getNoteNumber());
            }
        }

        MidiNodeHelpers::createNoteOffs (*arrangerActiveNoteList,
                                         pc.buffers.midi,
                                         midiSourceID,
                                         endTime.inSeconds(),
                                         getPlayHead().isPlaying());
    }
    else
    {
        // Back to the arranger in the middle of this block (the last playing slot stops there):
        // nothing of the arranger before that position
        const auto startFrame = beatToSamplePosition (slotStatus.beatsUntilLastPlayingStops,
                                                      editBeatRange.getLength(), numFrames);
        const auto startTime = TimePosition::fromSamples (startFrame, getSampleRate());

        if (numSourceChannels > 0 && startFrame < numFrames)
        {
            auto sourceSubView = sourceBuffers.audio.fromFrame (startFrame);
            arrangerSampleFader->push (sourceSubView);
            choc::buffer::add (destAudioView.getFirstChannels (numSourceChannels).fromFrame (startFrame), sourceSubView);
        }

        if (sourceBuffers.midi.isNotEmpty())
        {
            pc.buffers.midi.isAllNotesOff = sourceBuffers.midi.isAllNotesOff;

            for (auto& m : sourceBuffers.midi)
            {
                if (m.getTimeStamp() < startTime.inSeconds())
                    continue;

                pc.buffers.midi.add (m);

                if (m.isNoteOn())
                    arrangerActiveNoteList->startNote (m.getChannel(), m.getNoteNumber());
                else if (m.isNoteOff())
                    arrangerActiveNoteList->clearNote (m.getChannel(), m.getNoteNumber());
            }
        }
    }
}

void ArrangerLauncherSwitchingNode::sortPlayingOrQueuedClipsFirst()
{
    using enum LaunchHandle::PlayState;
    using enum LaunchHandle::QueueState;

    auto stateToValue = [] (const LaunchHandle& lh)
    {
        if (lh.getPlayingStatus() == playing) return 1;

        if (auto q = lh.getQueuedStatus())
        {
            if (q == playQueued) return 2;
            if (q == stopQueued) return 3;
        }

        return 4;
    };

    // Snapshot each node's sort rank once, before sorting: the play/queue state is
    // updated by the audio thread, so re-reading it while sorting could give a node
    // different ranks. This runs on the audio thread for every block, so nothing is
    // allocated: the ranks live on the stack and the nodes are sorted in place
    // (insertion sort, stable; a track has a handful of slots - any past maxRanked
    // keep their order at the end).
    constexpr size_t maxRanked = 256;
    const auto numRanked = std::min (launcherNodes.size(), maxRanked);
    int ranks[maxRanked];

    for (size_t i = 0; i < numRanked; ++i)
        ranks[i] = stateToValue (launcherNodes[i]->getLaunchHandle());

    for (size_t i = 1; i < numRanked; ++i)
    {
        for (size_t j = i; j > 0 && ranks[j - 1] > ranks[j]; --j)
        {
            std::swap (ranks[j - 1], ranks[j]);
            std::swap (launcherNodes[j - 1], launcherNodes[j]);
        }
    }
}

void ArrangerLauncherSwitchingNode::updatePlaySlotsState()
{
    for (auto& n : launcherNodesCopy)
    {
        if (auto lh = n->getLaunchHandleIfNotUnique())
        {
            // A slot queued to stop is on its way back to the arranger: latching the launcher now
            // would keep the track silent after the stop
            if (lh->getPlayingStatus() == LaunchHandle::PlayState::playing
                && lh->getQueuedStatus() != LaunchHandle::QueueState::stopQueued)
            {
                track->playSlotClips = true;
                return;
            }
        }
    }
}

//==============================================================================
choc::buffer::FrameCount ArrangerLauncherSwitchingNode::beatToSamplePosition (std::optional<BeatDuration> beat, BeatDuration numBeats, choc::buffer::FrameCount numFrames)
{
    if (! beat)
        return 0;

    if (numBeats == 0_bd)
        return 0;

    const auto framesPerBeats = numFrames / numBeats.inBeats();
    return static_cast<choc::buffer::FrameCount> (std::round (beat->inBeats() * framesPerBeats));
}

ArrangerLauncherSwitchingNode::SlotClipStatus ArrangerLauncherSwitchingNode::getSlotsStatus (const std::vector<std::unique_ptr<SlotControlNode>>& launcherNodes,
                                                                                             BeatRange editBeatRange, MonotonicBeat monotonicBeat)
{
    SlotClipStatus status;

    const BeatRange blockRange (monotonicBeat.v, editBeatRange.getLength());

    for (auto& n : launcherNodes)
    {
        const auto& lh = n->getLaunchHandle();

        if (lh.getPlayingStatus() == LaunchHandle::PlayState::playing)
            status.anyClipsPlaying = true;

        if (lh.getQueuedStatus() == LaunchHandle::QueueState::playQueued)
        {
            status.anyClipsQueued = true;

            const auto queuedPos = lh.getQueuedEventPosition();

            if (! queuedPos)
            {
                status.beatsUntilQueuedStartTrimmedToBlock = 0_bd;
                status.beatsUntilQueuedStart = 0_bd;
            }

            if (queuedPos && blockRange.contains (queuedPos->v))
                status.beatsUntilQueuedStartTrimmedToBlock = queuedPos->v - blockRange.getStart();
        }

        if (lh.getQueuedStatus() == LaunchHandle::QueueState::stopQueued)
        {
            status.anyClipsQueued = true;
            const auto queuedPos = lh.getQueuedEventPosition();

            if (! queuedPos)
                status.beatsUntilQueuedStopTrimmedToBlock = 0_bd;

            if (queuedPos && blockRange.contains (queuedPos->v))
                status.beatsUntilQueuedStopTrimmedToBlock = queuedPos->v - blockRange.getStart();
        }

        // Which playing slots hold the arranger for the whole block, and where the last one stops
        if (lh.getPlayingStatus() == LaunchHandle::PlayState::playing)
        {
            const auto queuedPos = lh.getQueuedEventPosition();
            const bool stopsInBlock = lh.getQueuedStatus() == LaunchHandle::QueueState::stopQueued
                                        && (! queuedPos || blockRange.contains (queuedPos->v)
                                            || queuedPos->v < blockRange.getStart());

            if (! stopsInBlock)
            {
                status.anyClipsPlayingThroughBlock = true;
            }
            else
            {
                const auto stopBeats = queuedPos && queuedPos->v > blockRange.getStart()
                                           ? queuedPos->v - blockRange.getStart() : 0_bd;

                if (! status.beatsUntilLastPlayingStops || stopBeats > *status.beatsUntilLastPlayingStops)
                    status.beatsUntilLastPlayingStops = stopBeats;
            }
        }
    }

    if (status.anyClipsPlayingThroughBlock)
        status.beatsUntilLastPlayingStops.reset();

    return status;
}

//==============================================================================
void ArrangerLauncherSwitchingNode::sharedTimerCallback()
{
    if (activeNode && activeNode->load (std::memory_order_acquire) == this)
        updatePlaySlotsState();
}

} // namespace tracktion::inline engine
