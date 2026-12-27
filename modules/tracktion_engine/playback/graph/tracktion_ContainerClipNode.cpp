/*
    ,--.                     ,--.     ,--.  ,--.
  ,-'  '-.,--.--.,--,--.,---.|  |,-.,-'  '-.`--' ,---. ,--,--,      Copyright 2024
  '-.  .-'|  .--' ,-.  | .--'|     /'-.  .-',--.| .-. ||      \   Tracktion Software
    |  |  |  |  \ '-'  \ `--.|  \  \  |  |  |  |' '-' '|  ||  |       Corporation
    `---' `--'   `--`--'`---'`--'`--' `---' `--' `---' `--''--'    www.tracktion.com

    Tracktion Engine uses a GPL/commercial licence - see LICENCE.md for details.
*/

namespace tracktion::inline engine {

/// Objekat 0064 - the container whose content is being processed on this thread. @see BridgeTapSource::ContainerFrame
static thread_local const BridgeTapSource::ContainerFrame* objCurrentContainerFrame = nullptr;

//==============================================================================
//==============================================================================
ContainerClipNode::ContainerClipNode (ProcessState& editProcessState,
                                      EditItemID clipID,
                                      BeatRange position,
                                      BeatDuration offset,
                                      BeatRange clipLoopRange,
                                      std::unique_ptr<Node> inputNode,
                                      int latencyNumSamples)
    : TracktionEngineNode (editProcessState),
      containerClipID (clipID),
      clipPosition (position),
      loopRange (clipLoopRange),
      clipOffset (offset),
      pluginLatencyNumSamples (std::max (0, latencyNumSamples)),
      input (std::move (inputNode))
{
    if (auto parentTempoPosition = getProcessState().getTempoSequencePosition())
    {
        tempoPosition = std::make_unique<tempo::Sequence::Position> (*parentTempoPosition);

        // At the moment, this won't work correctly with complex tempo changes and the
        // contained clips will use the tempo conversions of the main Edit. This needs
        // to be added by using the ProcessState directly for tempo conversions with a
        // specified offset
//ddd        jassert (getProcessState().getTempoSequence()->getNumTempos() == 1);
    }

    assert (input);
    setOptimisations ({ tracktion::graph::ClearBuffers::no,
                        tracktion::graph::AllocateAudioBuffer::yes });
}

//==============================================================================
tracktion::graph::NodeProperties ContainerClipNode::getNodeProperties()
{
    // Reset the NodeID as we need to be findable between graph loads to keep the same internal NodePlayer
    nodeProperties.nodeID = 0;

    // Calculated from hashing a string view of "ContainerClipNode"
    const auto hashSalt = 9088803362895930667;
    hash_combine (nodeProperties.nodeID, hashSalt);
    hash_combine (nodeProperties.nodeID, containerClipID.getRawID());

    return nodeProperties;
}

std::vector<tracktion::graph::Node*> ContainerClipNode::getDirectInputNodes()
{
    return {};
}

std::vector<Node*> ContainerClipNode::getInternalNodes()
{
    // Patch local Objekat — le graphe englobant ne doit PAS voir nos nœuds internes.
    //
    // createNodeMap() recurse dans getInternalNodes() pour bâtir sortedNodes, la table
    // que findNode/findNodeWithID balaient sur l'ANCIEN graphe à chaque reconstruction.
    // Or nos nœuds internes n'appartiennent pas au graphe englobant : ils vivent dans
    // le NodeGraph local du player du container, dont la durée de vie est indépendante.
    // Deux façons de dangling en découlent :
    //   - les pointeurs sont relevés AVANT que le player local ne prenne le sous-arbre
    //     et ne le re-transforme (transformNodes peut détruire des nœuds) ;
    //   - poser un nouveau graphe local détruit le précédent, alors que l'ancien graphe
    //     englobant — toujours en cours d'utilisation comme nodeGraphToReplace — pointe
    //     encore dessus.
    // D'où un dynamic_cast sur mémoire libérée (EXC_BAD_ACCESS) dès la 2e reconstruction.
    //
    // getDirectInputNodes() renvoie déjà {} pour la même raison d'isolement : le container
    // est une frontière de graphe. Le ContainerClipNode lui-même reste dans orderedNodes,
    // donc findNodeWithID<ContainerClipNode> le retrouve et la continuité du PlayerContext
    // est préservée ; la continuité des nœuds internes, elle, se fait via le graphe local.
    //
    // Contrepartie assumée : un clip qui entre dans un groupe (ou en sort) ne retrouve pas
    // son prédécesseur d'un graphe à l'autre — au pire une discontinuité au moment du
    // regroupement, là où l'ancien comportement plantait.
    return {};
}

void ContainerClipNode::prepareToPlay (const tracktion::graph::PlaybackInitialisationInfo& info)
{
    if (! input)
    {
        assert (player != nullptr && player->getSampleRate() == info.sampleRate);
        return;
    }

    ContainerClipNode* oldNode = nullptr;

    const auto now = TimePosition::fromSamples (getPlayHead().getPosition(), info.sampleRate);
    constexpr auto margin = TimeDuration::fromSeconds (1.0);
    const bool isUnderHead = getPlayHead().isPlaying()
                              && now + margin >= tempoPosition->set (clipPosition.getStart())
                              && now - margin <= tempoPosition->set (clipPosition.getEnd());

    if (info.nodeGraphToReplace != nullptr)
    {
        oldNode = findNodeWithID<ContainerClipNode> (*info.nodeGraphToReplace, getNodeProperties().nodeID);

        if (oldNode != nullptr)
            transport = oldNode->transport;
        else if (isUnderHead)
            oldNode = findWhatThisContinues (*info.nodeGraphToReplace, now);
    }

    if (! transport)
    {
        transport = std::make_shared<LocalTransport>();

        // The nodes inside look for what they continue at the head's position, @see process()
        if (isUnderHead)
        {
            const auto origin = tempoPosition->set (clipPosition.getStart() - clipOffset);
            const auto loopStart = tempoPosition->set (loopRange.getStart());
            const auto loopLength = (tempoPosition->set (loopRange.getEnd()) - loopStart).inSeconds();
            auto local = (now - origin).inSeconds() + pluginLatencyNumSamples / info.sampleRate;

            if (loopLength > 0.0)
                local = std::fmod (std::max (0.0, local), loopLength);

            transport->playHead.play();
            transport->playHead.overridePosition ((int64_t) std::llround ((loopStart.inSeconds() + local) * info.sampleRate));
        }

        // We need to create our own Tempo::Position as we'll apply an offset so it stays in sync with the Edit's tempo sequence
        // Make sure we do this before we overwrite the default ProcessState
        if (auto tempoSequence = getProcessState().getTempoSequence())
            transport->processState.setTempoSequence (tempoSequence);
    }

    // Set the ProcessState used for all the child nodes so they use the local time, not the Edit time
    visitNodes (*input,
                [localProcessState = &transport->processState] (auto& node)
                {
                    if (auto ten = dynamic_cast<TracktionEngineNode*> (&node))
                        ten->setProcessState (*localProcessState);

                    for (auto internalNode : node.getInternalNodes())
                        if (auto ten = dynamic_cast<TracktionEngineNode*> (internalNode))
                            ten->setProcessState (*localProcessState);
                }, true);

    player = std::make_unique<TracktionNodePlayer> (transport->processState);
    player->setNumThreads (0);
    player->setNodeContinuing (std::move (input),
                               oldNode != nullptr && oldNode->player != nullptr ? oldNode->player->getLastGraph() : nullptr,
                               info.sampleRate, info.blockSize);
}

/** The wave nodes under a node, those a CombiningNode keeps to itself included. */
static void collectWaveNodes (Node& root, std::vector<WaveNodeRealTime*>& found)
{
    visitNodes (root, [&found] (auto& node)
    {
        if (auto wave = dynamic_cast<WaveNodeRealTime*> (&node))
            found.push_back (wave);

        for (auto internal : node.getInternalNodes())
            if (internal != nullptr)
                collectWaveNodes (*internal, found);
    }, true);
}

/** objekat 0065: the piece a cut has just made carries on what another container was playing. The two do not share an ID,
    nor even a local time (the children of the right piece are moved to its start): they are told by what they play. */
ContainerClipNode* ContainerClipNode::findWhatThisContinues (NodeGraph& oldGraph, TimePosition now)
{
    std::vector<WaveNodeRealTime*> ours;
    collectWaveNodes (*input, ours);

    // The one that is playing: the pieces already cut from the same group play the same matter too, before and after.
    const auto distanceFromHead = [&] (ContainerClipNode& n)
    {
        return std::max ({ 0.0, (n.tempoPosition->set (n.clipPosition.getStart()) - now).inSeconds(),
                                (now - n.tempoPosition->set (n.clipPosition.getEnd())).inSeconds() });
    };

    ContainerClipNode* best = nullptr;
    int bestCount = 0;
    double bestDistance = 0.0;

    for (auto& entry : oldGraph.sortedNodes)
    {
        auto other = dynamic_cast<ContainerClipNode*> (entry.node);

        if (other == nullptr || other->player == nullptr || other->player->getLastGraph() == nullptr)
            continue;

        int count = 0;

        for (auto& inner : other->player->getLastGraph()->sortedNodes)
            if (auto wave = dynamic_cast<WaveNodeRealTime*> (inner.node))
                count += std::any_of (ours.begin(), ours.end(), [wave] (auto w) { return w->playsSameMatterAs (*wave); }) ? 1 : 0;

        if (count == 0)
            continue;

        if (const auto distance = distanceFromHead (*other);
            best == nullptr || distance < bestDistance || (distance == bestDistance && count > bestCount))
        {
            best = other;
            bestCount = count;
            bestDistance = distance;
        }
    }

    return best;
}

bool ContainerClipNode::isReadyToProcess()
{
    return true;
}

void ContainerClipNode::process (ProcessContext& pc)
{
    // Patch local Objekat — vide notre buffer MIDI de sortie : personne d'autre ne le fait.
    //
    // setOptimisations ({ ClearBuffers::no, … }) dispense Node::process de vider les DEUX
    // buffers du nœud, audio et midi. Pour l'audio le contrat est repris par le CombiningNode
    // (tempAudioBuffer.clear()) ou par le TimedNode (@see 0012) ; ni l'un ni l'autre ne touche
    // au MIDI, et midiBuffer est un MEMBRE du nœud, persistant d'un bloc à l'autre. Or notre
    // player local ne fait qu'AJOUTER dedans (NodePlayer : pc.buffers.midi.mergeFrom).
    //
    // Sans ce vidage les messages du bloc précédent restent — avec leur timestamp, situé dans
    // [0, taille de bloc) — et repartent au bloc suivant : l'instrument posé en tête de la
    // plugin-list du container reçoit le même note-on à CHAQUE bloc, et la liste grossit sans
    // borne. C'est le larsen du 0012, côté MIDI ; il ne s'entend que depuis 0021, seul un
    // container qui héberge un MidiClip produisant du MIDI.
    //
    // Vidé AVANT le garde de fenêtre : un bloc hors fenêtre sort sans rien écrire et
    // ré-émettrait sinon le dernier bloc joué (le piège du tap en attente, @see 0014).
    pc.buffers.midi.clear();

    const auto sectionEditSampleRange = getTimelineSampleRange();
    const auto sampleRate = getSampleRate();

    // Bornes du clip en samples d'Edit, décalées de -L : à l'instant T on produit le matériau
    // de T+L, pour que la chaîne de plugins — qui retarde de L — le remette en place.
    const TimeRange clipTimeRange (tempoPosition->set (clipPosition.getStart()),
                                   tempoPosition->set (clipPosition.getEnd()));
    const auto clipSampleRangeUnshifted = toSamples (clipTimeRange, sampleRate);
    const juce::Range<int64_t> clipSampleRange (clipSampleRangeUnshifted.getStart() - pluginLatencyNumSamples,
                                                clipSampleRangeUnshifted.getEnd()   - pluginLatencyNumSamples);

    // Fenêtre d'activation élargie : L avant (les FIFOs se remplissent), 2L après (elles se
    // vident). Mêmes marges que ContainerClip::getHead()/getTail() donne au CombiningNode ;
    // si elles ne concordaient pas, le garde ci-dessous annulerait le pré-roll qu'on vient
    // de demander.
    const auto activeSampleRange = clipSampleRange.withStart (clipSampleRange.getStart() - pluginLatencyNumSamples)
                                                  .withEnd (clipSampleRange.getEnd() + 2 * pluginLatencyNumSamples);

    // Objekat 0059 — stopped, the block has no length: a head standing ON the start is inside
    // (one sample of tolerance, @see combining_node_utils::startsBeforeEndOf).
    const auto sectionEnd = sectionEditSampleRange.isEmpty() ? sectionEditSampleRange.getStart() + 2
                                                             : sectionEditSampleRange.getEnd();

    if (sectionEnd <= activeSampleRange.getStart()
        || sectionEditSampleRange.getStart() >= activeSampleRange.getEnd())
       return;

    // Set playHead loop range using loopRange
    // Find ref offset from clip time
    // If playhead position was overriden, pass this on to the PlayHeadState
    // Process buffer
    // Add an offset to ProcessState so the tempo positions can be synced up

    auto& editPlayHead = getPlayHead();
    auto& editPlayHeadState = getPlayHeadState();
    auto& localPlayHead = transport->playHead;

    // Calculate sample positions of clip as these will vary when the tempo changes
    const auto editStartBeatOfLocalTimeline = clipPosition.getStart() - clipOffset;
    const auto editStartTimeOfLocalTimeline = tempoPosition->set (editStartBeatOfLocalTimeline);

    const TimeRange loopTimeRange (tempoPosition->set (loopRange.getStart()),
                                   tempoPosition->set (loopRange.getEnd()));
    const auto loopRangeSamples = toSamples (loopTimeRange, sampleRate);


    // Updated the PlayHead so the position/play setting below is in sync
    localPlayHead.setReferenceSampleRange (pc.referenceSampleRange);

    // We don't want to update the playhead position as we'll do that manually below to avoid triggering playhead jumps
    if (! loopRangeSamples.isEmpty())
    {
        if (localPlayHead.getLoopRange() != loopRangeSamples)
            localPlayHead.setLoopRange (true, loopRangeSamples, false);
    }
    // Patch local Objekat — une plage VIDE veut dire « plus de boucle », et il faut le DIRE au
    // playhead local. La branche ci-dessus ne sait qu'ARMER une boucle ; personne ne la
    // désarmait jamais. Or ce playhead appartient au PlayerContext, que `prepareToPlay` reprend
    // du graphe précédent pour garder la continuité : il SURVIT aux reconstructions. Couper la
    // boucle d'un groupe (`ContainerClip::setLoopRange({})`, posé par updateGroupWindow:)
    // reconstruisait donc bien le graphe, mais le playhead local continuait de replier — le
    // groupe jouait en boucle jusqu'au redémarrage de l'app.
    else if (localPlayHead.isLooping())
        localPlayHead.setLoopRange (false, {}, false);

    // Syncronise positions
    const auto playheadOffset = toSamples (editStartTimeOfLocalTimeline, sampleRate);
    transport->processState.setPlaybackSpeedRatio (getPlaybackSpeedRatio());

    // Lecture anticipée : +L AVANT le wrap de boucle, sinon l'avance sortirait de la plage
    // bouclée au lieu de repasser au début.
    int64_t newPosition = editPlayHead.getPosition() - playheadOffset + loopRangeSamples.getStart()
                            + pluginLatencyNumSamples;

    if (localPlayHead.isLooping())
        newPosition = localPlayHead.linearPositionToLoopPosition (newPosition, localPlayHead.getLoopRange());

    // N.B. on suit la contiguïté de l'EDIT, pas la nôtre. Hors fenêtre le CombiningNode ne nous
    // appelle pas, donc nos blocs à nous ne se suivent pas — tentant d'en faire un saut pour que
    // le graphe interne se réinitialise. À ne pas faire : les nœuds internes lisent par position
    // absolue, ils n'ont pas besoin du saut pour se placer, et le signaler ferait flusher les
    // readers des WaveNode (bloc de silence + fade, cf. tracktion_WaveNode.cpp) juste à l'entrée
    // du groupe — soit les premières ms perdues. Ce que le saut aurait purgé — les FIFOs de
    // latence — l'est déjà par le pré-roll de ContainerClip::getHead().
    //
    // Même raison de ne PAS passer par isContiguousWithPreviousBlock(), qui est faux au bouclage
    // de l'Edit (in/out du transport) alors que rien n'a sauté : le début de la boucle partait
    // au silence à chaque tour. Les deux fonctions ne diffèrent que par ce drapeau —
    // setPosition() == overridePosition() + userInteraction() — donc la position atterrit au même
    // endroit dans les deux cas. C'est d'ailleurs ce que fait WaveNode lui-même, qui exempte
    // explicitement isFirstBlockOfLoop() de sa purge.
    if (! editPlayHeadState.didPlayheadJump())
        localPlayHead.overridePosition (newPosition);
    else
        localPlayHead.setPosition (newPosition);

    // Syncronise playing state
    if (editPlayHead.isStopped() && ! localPlayHead.isStopped())
        localPlayHead.stop();

    if (editPlayHead.isPlaying() && ! localPlayHead.isPlaying())
        localPlayHead.play();

    assert (! localPlayHead.isLooping() || localPlayHead.getLoopRange().contains (localPlayHead.getPosition()));

    // Objekat 0049 (b) - a jump of the playhead makes the plugins around us flush their notes
    // (PluginNode: isAllNotesOff on didPlayheadJump): forget ours, they are already gone.
    if (editPlayHeadState.didPlayheadJump() && numHeldNotes > 0)
    {
        heldNotes.fill (0);
        numHeldNotes = 0;
    }

    // Process
    ProcessContext localPC { pc.numSamples, pc.referenceSampleRange,
                             { pc.buffers.audio, pc.buffers.midi } };
    {
        // Objekat 0064 - the content is played right here, on this thread (a player with no thread of its own).
        const BridgeTapSource::ContainerFrame frame { containerClipID, sectionEditSampleRange.getStart() + pluginLatencyNumSamples,
                                                      pc.referenceSampleRange.getStart(), sampleRate, objCurrentContainerFrame };
        const juce::ScopedValueSetter<const BridgeTapSource::ContainerFrame*> scope (objCurrentContainerFrame, &frame);
        player->process (localPC);
    }

    // Objekat 0049 (b) - follow what the content played, and in the LAST block we are called for,
    // end what is still held: after it the chain around us is not processed any more.
    trackHeldNotes (pc.buffers.midi);

    if (numHeldNotes > 0 && sectionEditSampleRange.getEnd() >= activeSampleRange.getEnd())
    {
        const auto blockSeconds = (double) pc.numSamples / sampleRate;
        const auto lastSample = std::max (0.0, blockSeconds - 1.0 / sampleRate);
        const auto atEnd = (double) (activeSampleRange.getEnd() - sectionEditSampleRange.getStart()) / sampleRate;

        releaseAllHeldNotes (pc.buffers.midi, juce::jlimit (0.0, lastSample, atEnd));
    }

    // Silence any samples before or after our edit time range.
    // N.B. les bornes sont celles décalées de -L : c'est le CONTENU du container qu'on borne
    // ici, pas la queue de sa chaîne de plugins — celle-ci vit en aval et doit continuer à
    // sonner pendant le tail.
    {
        const auto destBuffer = pc.buffers.audio;
        auto numSamplesToClearAtStart = std::min (clipSampleRange.getStart() - sectionEditSampleRange.getStart(), (SampleCount) destBuffer.getNumFrames());
        auto numSamplesToClearAtEnd = std::min (sectionEditSampleRange.getEnd() - clipSampleRange.getEnd(), (SampleCount) destBuffer.getNumFrames());

        if (numSamplesToClearAtStart > 0)
            destBuffer.getStart ((choc::buffer::FrameCount) numSamplesToClearAtStart).clear();

        if (numSamplesToClearAtEnd > 0)
            destBuffer.getEnd ((choc::buffer::FrameCount) numSamplesToClearAtEnd).clear();
    }
}

void ContainerClipNode::trackHeldNotes (const MidiMessageArray& midi)
{
    for (const auto& m : midi)
    {
        if (m.isNoteOn())
        {
            const auto slot = (m.getChannel() - 1) * 128 + m.getNoteNumber();

            if (slot >= 0 && slot < numHeldNoteSlots)
            {
                if (heldNotes[(size_t) slot] == 0)
                    ++numHeldNotes;

                heldNotes[(size_t) slot] = m.mpeSourceID + 1u;
            }
        }
        else if (m.isNoteOff())
        {
            const auto slot = (m.getChannel() - 1) * 128 + m.getNoteNumber();

            if (slot >= 0 && slot < numHeldNoteSlots && heldNotes[(size_t) slot] != 0)
            {
                heldNotes[(size_t) slot] = 0;
                --numHeldNotes;
            }
        }
        else if (m.isAllNotesOff() || m.isAllSoundOff())
        {
            const auto base = (m.getChannel() - 1) * 128;

            for (int n = 0; n < 128; ++n)
            {
                if (base + n < numHeldNoteSlots && heldNotes[(size_t) (base + n)] != 0)
                {
                    heldNotes[(size_t) (base + n)] = 0;
                    --numHeldNotes;
                }
            }
        }
    }
}

void ContainerClipNode::releaseAllHeldNotes (MidiMessageArray& midi, double timeInBlock)
{
    for (int slot = 0; slot < numHeldNoteSlots; ++slot)
    {
        if (const auto source = heldNotes[(size_t) slot]; source != 0)
        {
            midi.addMidiMessage (juce::MidiMessage::noteOff ((slot / 128) + 1, slot % 128), timeInBlock, source - 1u);
            heldNotes[(size_t) slot] = 0;
        }
    }

    numHeldNotes = 0;
}

//==============================================================================
//==============================================================================
// Objekat 0059
ObjLiveInputNode::ObjLiveInputNode (ProcessState& ps, EditItemID clipID, BeatRange position, TimeRange time,
                                    std::unique_ptr<Node> contentNode,
                                    std::vector<std::unique_ptr<Node>> liveInputs,
                                    std::shared_ptr<ContainerClip::ObjLiveState> liveState,
                                    int generationToUse)
    : TracktionEngineNode (ps),
      containerClipID (clipID),
      clipPosition (position),
      clipTime (time),
      content (std::move (contentNode)),
      lives (std::move (liveInputs)),
      state (std::move (liveState)),
      generation (generationToUse)
{
    assert (content && state);
    setOptimisations ({ tracktion::graph::ClearBuffers::no,
                        tracktion::graph::AllocateAudioBuffer::yes });
}

tracktion::graph::NodeProperties ObjLiveInputNode::getNodeProperties()
{
    auto props = content->getNodeProperties();

    for (auto& l : lives)
    {
        const auto p = l->getNodeProperties();
        props.hasAudio |= p.hasAudio;
        props.hasMidi |= p.hasMidi;
        props.numberOfChannels = std::max (props.numberOfChannels, p.numberOfChannels);
    }

    // The ones we may still have to end
    props.hasMidi = true;
    props.nodeID = 0;
    hash_combine (props.nodeID, (size_t) 0x0B7A0059);
    hash_combine (props.nodeID, containerClipID.getRawID());

    return props;
}

std::vector<tracktion::graph::Node*> ObjLiveInputNode::getDirectInputNodes()
{
    std::vector<Node*> nodes { content.get() };

    for (auto& l : lives)
        nodes.push_back (l.get());

    return nodes;
}

bool ObjLiveInputNode::isReadyToProcess()
{
    for (auto& l : lives)
        if (! l->hasProcessed())
            return false;

    return content->hasProcessed();
}

void ObjLiveInputNode::process (ProcessContext& pc)
{
    auto& destAudio = pc.buffers.audio;
    auto& destMidi = pc.buffers.midi;
    destAudio.clear();
    destMidi.clear();

    // A narrower source fills the channels it lacks with its last one (a mono input is heard in the middle).
    auto addWidening = [&destAudio] (choc::buffer::ChannelArrayView<float> source,
                                     choc::buffer::FrameCount start, choc::buffer::FrameCount end)
    {
        const auto numSource = source.getNumChannels();

        if (numSource == 0 || end <= start)
            return;

        for (choc::buffer::ChannelCount c = 0; c < destAudio.getNumChannels(); ++c)
            add (destAudio.getChannel (c).getFrameRange ({ start, end }),
                 source.getChannel (std::min (c, numSource - 1)).getFrameRange ({ start, end }));
    };

    const auto contentOutput = content->getProcessedOutput();
    addWidening (contentOutput.audio, 0, std::min (destAudio.getNumFrames(), contentOutput.audio.getNumFrames()));
    destMidi.mergeFrom (contentOutput.midi);

    // The notes held before something changed under them: a stretch we were not called for (the head was
    // out of the window), other devices, the monitoring switched off.
    if (state->playedGeneration != generation
        || state->nextReferenceSample != pc.referenceSampleRange.getStart())
        releaseHeldNotes (destMidi, 0.0);
    else if (getPlayHeadState().didPlayheadJump())
        releaseHeldNotes (destMidi, 0.0);       // the plugins flush on a jump, this one must forget too

    state->playedGeneration = generation;
    state->nextReferenceSample = pc.referenceSampleRange.getEnd();

    if (lives.empty())
        return;

    // The part of the block inside the window. Stopped, the block has no length on the timeline: it is in
    // or out as a whole (one sample of tolerance before the start: the head stands on a whole sample).
    const auto numFrames = destAudio.getNumFrames() > 0 ? destAudio.getNumFrames()
                                                         : (choc::buffer::FrameCount) pc.numSamples;
    const auto beats = getEditBeatRange();
    choc::buffer::FrameCount start = 0, end = numFrames;
    bool leaves = false;

    if (beats.isEmpty())
    {
        if (beats.getStart() + combining_node_utils::stoppedTolerance <= clipPosition.getStart()
            || beats.getStart() >= clipPosition.getEnd())
            end = 0;
    }
    else
    {
        const auto toFrame = [&] (BeatPosition b)
        {
            const auto proportion = (b - beats.getStart()).inBeats() / beats.getLength().inBeats();
            return (choc::buffer::FrameCount) juce::jlimit (0.0, (double) numFrames, std::round (proportion * numFrames));
        };

        start = toFrame (clipPosition.getStart());
        end = toFrame (clipPosition.getEnd());
        leaves = beats.getEnd() >= clipPosition.getEnd() && ! loopsBackInside();
    }

    const auto startSeconds = start / getSampleRate();
    const auto endSeconds = end / getSampleRate();

    for (auto& l : lives)
    {
        const auto output = l->getProcessedOutput();
        addWidening (output.audio, start, std::min (end, output.audio.getNumFrames()));

        for (const auto& m : output.midi)
            if (end > start && m.getTimeStamp() >= startSeconds && m.getTimeStamp() < endSeconds)
                playNote (m, destMidi);
    }

    if (leaves || end <= start)
        releaseHeldNotes (destMidi, std::max (0.0, endSeconds - 1.0 / getSampleRate()));

    destMidi.sortByTimestamp();
}

bool ObjLiveInputNode::loopsBackInside()
{
    if (! getPlayHeadState().isLastBlockOfLoop())
        return false;

    const auto loopStart = getPlayHead().getLoopRange().getStart();
    const auto window = toSamples (clipTime, getSampleRate());

    return loopStart >= window.getStart() - 1 && loopStart < window.getEnd();
}

void ObjLiveInputNode::playNote (const MidiMessageWithSource& m, MidiMessageArray& dest)
{
    if (m.isNoteOnOrOff())
    {
        const auto slot = (size_t) ((m.getChannel() - 1) * 128 + m.getNoteNumber());

        if (slot < state->heldNotes.size())
        {
            const bool wasHeld = state->heldNotes[slot] != 0;

            if (m.isNoteOn())
            {
                state->heldNotes[slot] = m.mpeSourceID + 1u;
                state->numHeldNotes += wasHeld ? 0 : 1;
            }
            else
            {
                // The release of a key pressed out of the window: nothing was started, and the same
                // note may be sounding from the content.
                if (! wasHeld)
                    return;

                state->heldNotes[slot] = 0;
                --(state->numHeldNotes);
            }
        }
    }

    dest.add (m);
}

void ObjLiveInputNode::releaseHeldNotes (MidiMessageArray& dest, double timeInBlock)
{
    if (state->numHeldNotes == 0)
        return;

    for (size_t slot = 0; slot < state->heldNotes.size(); ++slot)
    {
        if (const auto source = std::exchange (state->heldNotes[slot], 0u); source != 0)
            dest.addMidiMessage (juce::MidiMessage::noteOff ((int) (slot / 128) + 1, (int) (slot % 128)),
                                 timeInBlock, source - 1u);
    }

    state->numHeldNotes = 0;
}

//==============================================================================
//==============================================================================
ObjAuxReturnNode::ObjAuxReturnNode (ProcessState& editProcessState,
                                    std::shared_ptr<tracktion::graph::Node> dependencyToUse,
                                    std::vector<Plugin::Ptr> sendersToUse,
                                    std::vector<Plugin::Ptr> auxChainPlugins,
                                    TimeRange auxTimeRange,
                                    int numChannelsToUse,
                                    size_t nodeIDToUse,
                                    int referenceLatencyNumSamples,
                                    std::shared_ptr<BridgeBuild> bridgeBuild,
                                    std::vector<int> bridgeReaderIndices,
                                    int declaredLatencyNumSamples,
                                    std::vector<std::shared_ptr<tracktion::graph::Node>> orderingInputs)
    : TracktionEngineNode (editProcessState),
      dependency (std::move (dependencyToUse)),
      orderingNodes (std::move (orderingInputs)),
      senderPlugins (std::move (sendersToUse)),
      chainPlugins (std::move (auxChainPlugins)),
      auxRange (auxTimeRange),
      numChannels (std::max (1, numChannelsToUse)),
      auxNodeID (nodeIDToUse),
      referenceLatency (std::max (0, referenceLatencyNumSamples)),
      bridge (std::move (bridgeBuild)),
      outputLatency (std::max (std::max (0, referenceLatencyNumSamples), declaredLatencyNumSamples))
{
    assert (dependency);

    if (bridge != nullptr)
        for (auto index : bridgeReaderIndices)
            bridgeReaders.push_back ({ index, {}, nullptr });

    for (auto& p : senderPlugins)
        if (auto send = dynamic_cast<ContainerAuxSend*> (p.get()))
            senders.push_back (send);

    // Le retard de chaque tap est connu dès ici : sa latence de prélèvement a été relevée à la
    // construction de la chaîne de son émetteur, qui précède forcément la nôtre (le nœud de
    // contenu est notre dépendance, et les envois vivent dedans). @see la doc de la classe.
    tapDelays.resize (senders.size());

    for (size_t i = 0; i < senders.size(); ++i)
        tapDelays[i].numSamples = std::max (0, referenceLatency - senders[i]->getTapLatencyNumSamples());

    setOptimisations ({ tracktion::graph::ClearBuffers::no,
                        tracktion::graph::AllocateAudioBuffer::yes });
}

tracktion::graph::NodeProperties ObjAuxReturnNode::getNodeProperties()
{
    tracktion::graph::NodeProperties props;
    props.hasAudio = true;
    props.hasMidi = false;
    props.numberOfChannels = numChannels;
    // Ce que ce nœud émet est aussi vieux que ce que le nœud de contenu émet : les taps ont été
    // remis à cet âge-là un par un. Le déclarer est ce qui fait retomber juste l'égalisation
    // d'aval. @see la doc de la classe.
    props.latencyNumSamples = outputLatency;
    props.nodeID = auxNodeID;

    return props;
}

std::vector<tracktion::graph::Node*> ObjAuxReturnNode::getDirectInputNodes()
{
    // L'audio de cette entrée n'est PAS consommé — seule l'arête compte, pour l'ordre.
    // Idem (patch 0053) pour les retours d'aux dont la chaîne envoie dans cet aux.
    std::vector<tracktion::graph::Node*> inputs { dependency.get() };

    for (auto& n : orderingNodes)
        inputs.push_back (n.get());

    return inputs;
}

void ObjAuxReturnNode::prepareToPlay (const tracktion::graph::PlaybackInitialisationInfo& info)
{
    // Patch 0039 — the plans exist once the pass is KEPT (rings sized, delays resolved).
    for (auto& r : bridgeReaders)
    {
        r.plan = bridge->readerPlan (r.index);
        r.counters = &bridge->counters (r.index);
    }

    if (! bridgeReaders.empty())
        bridgeScratch.setSize (2, std::max (1, info.blockSize), false, true, false);

    for (auto& d : tapDelays)
    {
        if (d.numSamples <= 0)
        {
            d.buffer.setSize (0, 0);
            continue;
        }

        // Capacité = retard + un bloc : une écriture de bloc ne peut alors enjamber la fin du
        // tampon qu'une fois, ce dont les deux copies ci-dessous se contentent.
        d.buffer.setSize (numChannels, d.numSamples + std::max (1, info.blockSize), false, true, true);
        d.buffer.clear();
        d.writePos = 0;
    }
}

// Somme un tap dans `dest`, à travers sa ligne à retard s'il en a une.
void ObjAuxReturnNode::addTap (const juce::AudioBuffer<float>* tap, int tapNumSamples,
                               TapDelay* delay, choc::buffer::ChannelArrayView<float> dest)
{
    const auto numDestFrames = (choc::buffer::FrameCount) dest.getNumFrames();
    const auto numDestChans  = (choc::buffer::ChannelCount) dest.getNumChannels();

    if (delay == nullptr)
    {
        // Chemin direct : aucune latence à rattraper, donc pas un octet alloué ni recopié.
        if (tap == nullptr || tapNumSamples <= 0)
            return;

        auto srcView = tracktion::graph::toBufferView (*const_cast<juce::AudioBuffer<float>*> (tap));

        const auto frames = std::min (numDestFrames, (choc::buffer::FrameCount) tapNumSamples);
        const auto chans  = std::min (numDestChans, srcView.getNumChannels());

        choc::buffer::add (dest.getChannelRange ({ 0, chans }).getStart (frames),
                           srcView.getChannelRange ({ 0, chans }).getStart (frames));
        return;
    }

    const auto capacity = (choc::buffer::FrameCount) delay->buffer.getNumSamples();

    if (capacity == 0 || numDestFrames == 0 || numDestFrames > capacity - (choc::buffer::FrameCount) delay->numSamples)
        return;   // bloc plus grand que prévu : mieux vaut ne rien émettre que déphaser la ligne

    auto line = tracktion::graph::toBufferView (delay->buffer);
    const auto chans = std::min (numDestChans, line.getNumChannels());
    const auto writePos = (choc::buffer::FrameCount) delay->writePos;

    // Découpe un intervalle circulaire de la ligne en une ou deux tranches contiguës.
    const auto sliceLine = [&] (choc::buffer::FrameCount start, choc::buffer::FrameCount num)
    {
        const auto firstNum = std::min (num, capacity - start);
        return std::pair { line.getChannelRange ({ 0, chans }).getFrameRange ({ start, start + firstNum }),
                           line.getChannelRange ({ 0, chans }).getFrameRange ({ 0, num - firstNum }) };
    };

    // 1) Écrire le bloc courant. Du silence là où l'envoi n'a rien produit : la ligne doit
    //    avancer du même nombre d'échantillons à chaque bloc, quoi qu'il arrive.
    {
        auto [w1, w2] = sliceLine (writePos, numDestFrames);
        w1.clear();
        w2.clear();

        if (tap != nullptr && tapNumSamples > 0)
        {
            auto srcView = tracktion::graph::toBufferView (*const_cast<juce::AudioBuffer<float>*> (tap));
            const auto tapChans  = std::min (chans, srcView.getNumChannels());
            const auto tapFrames = std::min (numDestFrames, (choc::buffer::FrameCount) tapNumSamples);
            const auto inFirst   = std::min (tapFrames, w1.getNumFrames());

            choc::buffer::copy (w1.getChannelRange ({ 0, tapChans }).getStart (inFirst),
                                srcView.getChannelRange ({ 0, tapChans }).getStart (inFirst));

            if (tapFrames > inFirst)
                choc::buffer::copy (w2.getChannelRange ({ 0, tapChans }).getStart (tapFrames - inFirst),
                                    srcView.getChannelRange ({ 0, tapChans }).getFrameRange ({ inFirst, tapFrames }));
        }
    }

    // 2) Lire ce qui a été écrit `numSamples` échantillons plus tôt, et le sommer.
    {
        const auto readPos = (writePos + capacity - (choc::buffer::FrameCount) delay->numSamples) % capacity;
        auto [r1, r2] = sliceLine (readPos, numDestFrames);

        choc::buffer::add (dest.getChannelRange ({ 0, chans }).getStart (r1.getNumFrames()), r1);

        if (r2.getNumFrames() > 0)
            choc::buffer::add (dest.getChannelRange ({ 0, chans }).getEnd (r2.getNumFrames()), r2);
    }

    delay->writePos = (int) ((writePos + numDestFrames) % capacity);
}

bool ObjAuxReturnNode::isReadyToProcess()
{
    if (! dependency->hasProcessed())
        return false;

    for (auto& n : orderingNodes)
        if (! n->hasProcessed())
            return false;

    return true;
}

void ObjAuxReturnNode::process (ProcessContext& pc)
{
    auto destAudio = pc.buffers.audio;
    destAudio.clear();

    // Purge des queues de la chaîne d'aux sur discontinuité.
    //
    // Cette branche vit dans le graphe INTERNE du container, lequel n'est processé que dans la
    // fenêtre de celui-ci. Hors fenêtre, une réverbe d'aux ne décroît donc pas : elle GÈLE, et
    // repart telle quelle à la réactivation suivante. En boucle, avec un groupe plus court que
    // la boucle, on réentendait au tour suivant la queue du tour précédent — comme une réverbe
    // qu'on aurait mise en pause. Un tour de boucle repart d'une chaîne propre.
    //
    // Un seul test suffit à couvrir les trois cas : la fin du dernier bloc traité. Elle ne
    // coïncide avec le début du bloc courant que si le temps s'est écoulé normalement — ni
    // rebouclage (le playhead local recule), ni saut du transport, ni passage hors fenêtre
    // (où l'on n'est pas appelé du tout).
    // À l'arrêt on ne juge rien : le transport rejoue la même tranche de temps bloc après bloc,
    // qu'on prendrait pour une discontinuité permanente — et on purgerait à chaque bloc. On ne
    // mémorise pas non plus la position : reprendre une lecture mise en pause repart forcément
    // du dernier bloc joué, donc de la queue là où elle en était, ce qui est le sens de « pause ».
    if (getPlayHead().isPlaying())
    {
        const auto blockRange = getTimelineSampleRange();
        // Tolérance : les bornes viennent d'une conversion depuis les beats, qui peut arrondir
        // d'un échantillon. Une vraie discontinuité se compte en blocs, jamais en samples.
        const bool contiguous = haveProcessedBlock
                             && std::abs (blockRange.getStart() - lastBlockEndSample) <= 4;

        if (! contiguous)
            for (auto& p : chainPlugins)
                if (p != nullptr)
                    p->reset();

        lastBlockEndSample = blockRange.getEnd();
        haveProcessedBlock = true;
    }

    const auto numDestFrames = (choc::buffer::FrameCount) destAudio.getNumFrames();
    const auto numDestChans  = (choc::buffer::ChannelCount) destAudio.getNumChannels();

    if (numDestFrames == 0 || numDestChans == 0)
        return;

    // Les taps sont TOUJOURS consommés, y compris hors de la fenêtre de l'aux : un tap laissé
    // en attente ressortirait tel quel à la réactivation suivante. C'est exactement le piège
    // du pré-roll (patch 0014) — ce qu'on croit jeter, on le rend audible plus tard. Idem pour
    // les lignes à retard : elles avancent à chaque bloc, tap ou pas.
    for (size_t i = 0; i < senders.size(); ++i)
    {
        int numSamples = 0;
        // nullptr : l'envoi n'a pas tourné ce bloc — son émetteur est hors de sa fenêtre, ou
        // bypassé. C'est le cas nominal et il ne coûte rien.
        auto tap = senders[i]->getAndClearAuxTap (numSamples);
        auto* delay = tapDelays[i].numSamples > 0 ? &tapDelays[i] : nullptr;

        if (tap == nullptr && delay == nullptr)
            continue;

        addTap (tap, numSamples, delay, destAudio);
    }

    // Patch 0039 — les envois du pont : chacun lit l'anneau de son tap à (début de bloc − retard).
    // Le niveau est déjà appliqué au tap ; ici on ne fait que sommer. Une lecture « torn » rend du
    // silence (l'ordre du graphe a été violé), jamais un bloc à moitié écrit.
    if (! bridgeReaders.empty() && (int) numDestFrames <= bridgeScratch.getNumSamples())
    {
        auto scratchView = tracktion::graph::toBufferView (bridgeScratch);
        float* dest[2] = { bridgeScratch.getWritePointer (0), bridgeScratch.getWritePointer (1) };
        const auto chans = std::min (numDestChans, (choc::buffer::ChannelCount) 2);

        for (auto& r : bridgeReaders)
        {
            if (r.plan.ring == nullptr || r.plan.status == objbridge::ReaderStatus::sourceAbsent)
                continue;

            const auto result = r.plan.ring->read (pc.referenceSampleRange.getStart() - (int64_t) r.plan.delay,
                                                   (int) numDestFrames, dest, 2);

            r.counters->blocksRead.fetch_add (1, std::memory_order_relaxed);

            if (result.framesCovered < (int) numDestFrames)
                r.counters->blocksUncovered.fetch_add (1, std::memory_order_relaxed);

            if (result.torn)
                r.counters->blocksTorn.fetch_add (1, std::memory_order_relaxed);

            if (result.framesCovered > 0 && ! result.torn)
                choc::buffer::add (destAudio.getChannelRange ({ 0, chans }),
                                   scratchView.getChannelRange ({ 0, chans }).getStart (numDestFrames));
        }
    }

    // Bornes de l'aux. Sans ça il sonnerait hors de sa propre fenêtre dès qu'un émetteur joue :
    // le nœud n'a pas de CombiningNode au-dessus de lui pour l'activer par tranches — c'est le
    // prix de l'arête de dépendance. Même geste que ContainerClipNode::process pour son contenu.
    //
    // N.B. les bornes sont décalées de +L : ce qu'on émet à l'instant T est le matériau de
    // T − L (on déclare L de latence), et c'est l'âge du MATÉRIAU qui doit tomber dans la
    // fenêtre. Même convention que PluginNode, qui recule d'autant le temps d'edit qu'il donne
    // à ses plugins.
    {
        const auto sectionRange = getTimelineSampleRange();
        const auto clipRange = toSamples (auxRange, getSampleRate()) + (SampleCount) outputLatency;

        auto numToClearAtStart = std::min (clipRange.getStart() - sectionRange.getStart(),
                                           (SampleCount) numDestFrames);
        auto numToClearAtEnd   = std::min (sectionRange.getEnd() - clipRange.getEnd(),
                                           (SampleCount) numDestFrames);

        if (numToClearAtStart > 0)
            destAudio.getStart ((choc::buffer::FrameCount) numToClearAtStart).clear();

        if (numToClearAtEnd > 0)
            destAudio.getEnd ((choc::buffer::FrameCount) numToClearAtEnd).clear();
    }
}

} // namespace tracktion::inline engine
