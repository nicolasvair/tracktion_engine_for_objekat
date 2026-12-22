/*
    ,--.                     ,--.     ,--.  ,--.
  ,-'  '-.,--.--.,--,--.,---.|  |,-.,-'  '-.`--' ,---. ,--,--,      Copyright 2024
  '-.  .-'|  .--' ,-.  | .--'|     /'-.  .-',--.| .-. ||      \   Tracktion Software
    |  |  |  |  \ '-'  \ `--.|  \  \  |  |  |  |' '-' '|  ||  |       Corporation
    `---' `--'   `--`--'`---'`--'`--' `---' `--' `---' `--''--'    www.tracktion.com

    Tracktion Engine uses a GPL/commercial licence - see LICENCE.md for details.
*/

namespace tracktion::inline engine {

//==============================================================================
/**
    A clip that can contain multiple other clips and mix their output together.

    This makes it possible to group, move, add effects etc. to a number of clips
    easily.
*/
class ContainerClip  : public AudioClipBase,
                       public ClipOwner
{
public:
    /** Creates a ContainerClip from a given state. @see ClipOwner::insertWaveClip. */
    ContainerClip (const juce::ValueTree&, EditItemID, ClipOwner&);

    /** Destructor. */
    ~ContainerClip() override;

    using Ptr = juce::ReferenceCountedObjectPtr<ContainerClip>;

    //==============================================================================
    /** @internal */
    juce::ValueTree& getClipOwnerState() override;
    /** @internal */
    EditItemID getClipOwnerID() override;
    /** @internal */
    Selectable* getClipOwnerSelectable() override;
    /** @internal */
    Edit& getClipOwnerEdit() override;

    //==============================================================================
    /** @internal */
    juce::File getOriginalFile() const override                 { return {}; }
    /** @internal */
    bool isUsingFile (const AudioFile&) override;

    //==============================================================================
    /** @internal */
    void initialise() override;
    /** @internal */
    void cloneFrom (Clip*) override;

    //==============================================================================
    /** @internal */
    juce::String getSelectableDescription() override;
    /** @internal */
    bool isMidi() const override;

    /** @internal */
    TimeDuration getSourceLength() const override;
    /** @internal */
    HashCode getHash() const override;

    // Patch local Objekat — le container ne surcharge PLUS compensatesOwnPluginLatency() : il
    // déclare sa latence comme n'importe quel clip et la PDC globale l'aligne.
    // @see Clip::compensatesOwnPluginLatency

    //==============================================================================
    /** Patch local Objekat — ce container n'est pas un GROUPE mais un BUS D'AUX interne.

        Un aux d'objekat est un objet à part entière : position, fenêtre, fades, lane, chaîne
        de FX, splittable, gelable. Le `ContainerClip` lui apporte tout ça gratuitement — il
        ne lui manque qu'une source, et c'est justement ce que ce drapeau change : au lieu de
        jouer des enfants (il n'en a aucun), il joue la somme des envois qui le visent.

        `createNodeForContainerClip` intercepte donc ses enfants aux AVANT de bâtir son
        `CombiningNode`, et leur donne un `ObjAuxReturnNode` pour source. Un aux qui n'est
        enfant d'aucun container ne produit aucun nœud : il n'y a pas de bus local à qui il
        appartiendrait, et c'est exactement la portée décidée pour l'étape 3.

        @see ObjAuxReturnNode, ContainerAuxSend
    */
    bool isObjAuxBus() const                                    { return objAuxBus; }

    /** @see isObjAuxBus */
    void setObjAuxBus (bool shouldBeAuxBus)                     { objAuxBus = shouldBeAuxBus; }

    //==============================================================================
    /** Objekat 0059 — LIVE INPUTS played through this container's own chain (monitoring a group).

        The devices named here (InputDevice::getDeviceID) are summed with the container's content,
        IN FRONT of its plugins, for as long as the playhead is inside the container — playing or
        stopped. Nothing is targeted and no monitor mode is read: whatever else listens to those
        devices is left alone.

        Runtime only: never in the ValueTree, so not saved, not undone, absent from a render's copy.
        The setter does not rebuild the graph: call Edit::restartPlayback() after it.
        @see ObjLiveInputNode
    */
    void setObjLiveInputs (const juce::StringArray& deviceIDs);

    /** @see setObjLiveInputs */
    const juce::StringArray& getObjLiveInputs() const           { return objLiveInputs; }

    /** True if this container, or one inside it, plays live inputs. */
    bool playsObjLiveInputs() const;

    /** The notes the live inputs hold in the chain. It outlives the graphs, so that switching the
        monitoring off (or to another device) can end them. */
    struct ObjLiveState
    {
        static constexpr int numSlots = 16 * 128;
        std::array<uint32_t, numSlots> heldNotes {};    // 0 = not held, otherwise the MPE source id + 1
        int numHeldNotes = 0;
        int playedGeneration = 0;                       // the generation the last block was played for
        int64_t nextReferenceSample = std::numeric_limits<int64_t>::min();
    };

    /** Null until the first setObjLiveInputs. Audio thread only, past the graph's construction. */
    std::shared_ptr<ObjLiveState> getObjLiveState() const       { return objLiveState; }

    /** Moves on each change of the devices. */
    int getObjLiveGeneration() const                            { return objLiveGeneration; }

    /** @internal */
    void setLoopDefaults() override;
    /** @internal */
    void setLoopRangeBeats (BeatRange) override;

    //==============================================================================
    /** @internal */
    void flushStateToValueTree() override;
    /** @internal */
    void pitchTempoTrackChanged() override;

private:
    //==============================================================================
    juce::ValueTree clipListState;

    // Patch local Objekat — @see isObjAuxBus
    juce::CachedValue<bool> objAuxBus;

    // Objekat 0059 — @see setObjLiveInputs
    juce::StringArray objLiveInputs;
    std::shared_ptr<ObjLiveState> objLiveState;
    int objLiveGeneration = 0;

    void clipCreated (Clip&) override;
    void clipAddedOrRemoved() override;
    void clipOrderChanged() override;
    void clipPositionChanged() override;

    //==============================================================================
    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (ContainerClip)
};

} // namespace tracktion::inline engine
