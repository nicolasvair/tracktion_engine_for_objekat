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
//==============================================================================
/**
*/
class ContainerClipNode final : public tracktion::graph::Node,
                                public TracktionEngineNode
{
public:
    ContainerClipNode (ProcessState& editProcessState,
                       EditItemID containerClipID,
                       BeatRange clipPosition,
                       BeatDuration clipOffset,
                       BeatRange clipLoopRange,
                       std::unique_ptr<Node>,
                       int pluginLatencyNumSamples = 0);

    //==============================================================================
    tracktion::graph::NodeProperties getNodeProperties() override;
    std::vector<Node*> getDirectInputNodes() override;
    std::vector<Node*> getInternalNodes() override;
    void prepareToPlay (const tracktion::graph::PlaybackInitialisationInfo&) override;
    bool isReadyToProcess() override;
    void process (ProcessContext&) override;

private:
    //==============================================================================
    const EditItemID containerClipID;
    const BeatRange clipPosition, loopRange;
    const BeatDuration clipOffset;

    // Patch local Objekat — latence de la PluginList posée AUTOUR de ce nœud, en samples.
    // On lit le contenu du container avec cette avance, pour que la sortie retardée d'autant
    // par la chaîne retombe alignée sur la timeline de l'Edit. La latence n'est PAS remontée au
    // CombiningNode de la piste : createNodeForClips passe ignoreLatency pour les clips
    // auto-compensés. @see Clip::compensatesOwnPluginLatency, ContainerClip::getHead.
    //
    // Corollaire : le temps d'edit vu par les plugins de cette chaîne doit être corrigé de +L,
    // faute de quoi ils se croient L trop tôt. PluginNode::setReadAheadNumSamples s'en charge,
    // posé par createNodeForContainerClip. Ce n'est pas cosmétique : un plugin qui se sert de
    // PluginRenderContext::editTime comme d'une porte coupait les L premiers samples du groupe.
    const int pluginLatencyNumSamples = 0;
    std::unique_ptr<tempo::Sequence::Position> tempoPosition;

    std::unique_ptr<tracktion::graph::Node> input;
    NodeProperties nodeProperties { input->getNodeProperties() };

    /** The container's own time: it outlives the graphs, so that a rebuild is not a jump. */
    struct LocalTransport
    {
        graph::PlayHead playHead;
        graph::PlayHeadState playHeadState { playHead };
        ProcessState processState { playHeadState };
    };

    std::shared_ptr<LocalTransport> transport;

    /** objekat 0065: one player per node, never handed from one graph to the next. Handed over, it received the NEW
        content as soon as this node was prepared, while the old graph was still playing it: a group cut behind the
        head fell silent for as long as the rest of the project took to build. */
    std::unique_ptr<TracktionNodePlayer> player;

    ContainerClipNode* findWhatThisContinues (NodeGraph&, TimePosition now);

    // Objekat 0049 (b) - the notes this node has handed to the chain around it and not yet ended.
    // The chain (an instrument mounted on the group) is only called while this node is inside its
    // activation window: a note still held at the window's end would never receive its note-off, stay
    // frozen in the instrument and sound again on the next entry into the window. Fixed size, no
    // allocation on the audio thread; 0 = not held, otherwise the MPE source id + 1.
    static constexpr int numHeldNoteSlots = 16 * 128;
    std::array<uint32_t, numHeldNoteSlots> heldNotes {};
    int numHeldNotes = 0;

    void trackHeldNotes (const MidiMessageArray&);
    void releaseAllHeldNotes (MidiMessageArray&, double timeInBlock);
};


//==============================================================================
//==============================================================================
/** Objekat 0059 — adds LIVE INPUTS to a container's content, in front of the container's plugins.

    Heard only while the playhead is inside the container's window, playing or stopped: the gate is
    here, on the block, and the CombiningNode above does not call us outside anyway.

    MIDI: the instrument around us is only called inside the window, so a key still held when the head
    leaves would never get its note-off (the trap of 0049). The notes are therefore followed and
    ended: in the last block of the window (unless the transport's loop goes straight back inside: looping
    a group keeps the keys that are down), on the first block after a gap in the processing, and when
    the devices changed. The state belongs to the ContainerClip and outlives the graphs.

    The content's latency is declared and the live is NOT delayed to match it: a live input has no
    place on the timeline to be aligned with, and less delay is better.
    @see ContainerClip::setObjLiveInputs
*/
class ObjLiveInputNode final : public tracktion::graph::Node,
                               public TracktionEngineNode
{
public:
    ObjLiveInputNode (ProcessState&, EditItemID containerClipID, BeatRange clipPosition, TimeRange clipTime,
                      std::unique_ptr<Node> content, std::vector<std::unique_ptr<Node>> liveInputs,
                      std::shared_ptr<ContainerClip::ObjLiveState>, int generation);

    tracktion::graph::NodeProperties getNodeProperties() override;
    std::vector<Node*> getDirectInputNodes() override;
    bool isReadyToProcess() override;
    void process (ProcessContext&) override;

private:
    const EditItemID containerClipID;
    const BeatRange clipPosition;
    const TimeRange clipTime;
    const std::unique_ptr<Node> content;
    const std::vector<std::unique_ptr<Node>> lives;
    const std::shared_ptr<ContainerClip::ObjLiveState> state;
    const int generation;

    void playNote (const MidiMessageWithSource&, MidiMessageArray&);
    void releaseHeldNotes (MidiMessageArray&, double timeInBlock);
    bool loopsBackInside();
};

//==============================================================================
//==============================================================================
/** Patch local Objekat — source d'un BUS D'AUX interne à un ContainerClip.

    Émet la somme des envois (`ContainerAuxSend`) qui visent l'aux, puis la chaîne de FX de
    l'aux et ses fades sont posées par-dessus par `createNodeForContainerClip`, et le tout est
    sommé avec la sortie sèche du container.

    **Le seul point non négociable de ce nœud : `dependency`.** Il s'agit du `CombiningNode`
    des enfants du container, déclaré en ENTRÉE DIRECTE alors que son audio n'est pas utilisé.
    C'est cette arête, et elle seule, qui garantit que tous les envois ont écrit avant qu'on
    les lise : deux nœuds frères d'un `SummingNode` n'ont aucun ordre relatif garanti. Le
    `ConnectedNode` de la branche sèche possède le même nœud — même partage de `shared_ptr`
    que le dépliage d'un bloc parallèle, où c'est déjà éprouvé.

    N.B. `ClearBuffers::no` : le nœud vide lui-même son buffer avant de sommer. Ne pas s'en
    remettre au framework ici — @see le patch `0012`, où ~15 types comptaient sur le
    `CombiningNode` pour vider et où plus personne ne le faisait.

    **Alignement (PDC).** Un tap est prélevé au MILIEU du graphe — à la fin de la chaîne de son
    émetteur — alors que toute l'égalisation de latence se fait en aval : le rembourrage qui met
    les clips d'une lane d'accord entre eux, puis les `LatencyNode` que le `SummingNode` pose
    entre ses branches. La copie humide manque donc de tout ce retard-là, et d'un montant qui
    diffère d'un émetteur à l'autre.

    Ce nœud le rattrape avec une règle en une ligne : **retarder le tap i de
    `référence − tapLatence_i`, et DÉCLARER `référence`**. La référence est la latence du nœud
    de contenu — celui-là même auquel le retour sera sommé. Il suffit alors que
    `tapLatence_i + retard_i` soit égal à la latence déclarée pour que l'égalisation d'aval
    retombe exactement juste, quelle que soit la précision par ailleurs de la PDC amont : c'est
    la définition même de ce que « déclarer une latence » veut dire dans ce graphe. La référence
    majore toujours les taps (elle est un max sur des chemins qui les contiennent), donc les
    retards sont positifs.

    Corollaire : les bornes de la fenêtre de l'aux se lisent sur le temps du MATÉRIAU, décalé de
    la latence déclarée — même convention que `PluginNode`, qui recule le temps d'edit qu'il
    donne à ses plugins.
*/
class ObjAuxReturnNode final : public tracktion::graph::Node,
                               public TracktionEngineNode
{
public:
    ObjAuxReturnNode (ProcessState& editProcessState,
                      std::shared_ptr<tracktion::graph::Node> dependency,
                      std::vector<Plugin::Ptr> senders,
                      std::vector<Plugin::Ptr> auxChainPlugins,
                      TimeRange auxTimeRange,
                      int numChannels,
                      size_t nodeID,
                      int referenceLatencyNumSamples,
                      // Patch 0039 — the BRIDGE sends: the readers (BridgeBuild::registerAuxReaders) that feed
                      // this aux, one per send, and the latency X they share (>= the reference). Without a
                      // build the node is the legacy one, byte for byte. docs/plan_sends_rework.md §A.2.
                      std::shared_ptr<BridgeBuild> bridgeBuild = {},
                      std::vector<int> bridgeReaderIndices = {},
                      int declaredLatencyNumSamples = 0,
                      // Patch 0053 — the aux returns of the SAME level whose chain holds a send that aims at
                      // this aux (an aux sending to an aux). Like `dependency`, an ORDER edge only: their
                      // audio is not consumed, but they must have run — their send tap writes the ring this
                      // node's readers read. Empty (the usual case) = the node is the one of patch 0039.
                      std::vector<std::shared_ptr<tracktion::graph::Node>> orderingInputs = {});

    //==============================================================================
    tracktion::graph::NodeProperties getNodeProperties() override;
    std::vector<tracktion::graph::Node*> getDirectInputNodes() override;
    void prepareToPlay (const tracktion::graph::PlaybackInitialisationInfo&) override;
    bool isReadyToProcess() override;
    void process (ProcessContext&) override;

private:
    //==============================================================================
    /** Ligne à retard d'UN tap. Circulaire, allouée dans prepareToPlay, et seulement pour les
        envois dont le retard est non nul — le cas courant (aucune latence nulle part) ne coûte
        donc rien. Elle avance à chaque bloc même quand l'envoi n'a rien écrit : une ligne à
        retard qui saute des blocs ne retarde plus de ce qu'elle annonce.
    */
    struct TapDelay
    {
        juce::AudioBuffer<float> buffer;
        int numSamples = 0;
        int writePos = 0;
    };

    void addTap (const juce::AudioBuffer<float>* tap, int tapNumSamples,
                 TapDelay*, choc::buffer::ChannelArrayView<float> dest);

    //==============================================================================
    std::shared_ptr<tracktion::graph::Node> dependency;

    // Patch 0053 — @see le constructeur.
    std::vector<std::shared_ptr<tracktion::graph::Node>> orderingNodes;

    // Les Ptr tiennent les plugins en vie ; le vecteur parallèle évite un dynamic_cast par bloc.
    std::vector<Plugin::Ptr> senderPlugins;
    std::vector<ContainerAuxSend*> senders;

    // Chaîne de FX de CET aux — elle vit en AVAL de ce nœud, mais c'est ici qu'on sait quand
    // purger ses queues. @see le garde de contiguïté dans process().
    std::vector<Plugin::Ptr> chainPlugins;
    // Fin (en samples de la timeline locale) du dernier bloc traité. Sert à repérer les
    // discontinuités : rebouclage, saut du transport, ou simple sortie de la fenêtre du
    // container — auquel cas ce nœud n'est pas appelé du tout. Le booléen distingue « pas
    // encore de bloc » d'une position (une sentinelle numérique déborderait à la soustraction).
    int64_t lastBlockEndSample = 0;
    bool    haveProcessedBlock = false;
    // Parallèle à `senders` : la ligne à retard de chacun (vide si son retard est nul).
    std::vector<TapDelay> tapDelays;

    // Bornes de l'aux, en temps d'EDIT. Comparables telles quelles au temps local du container :
    // son offset vaut le début de son étendue, donc temps local == temps edit (invariant posé
    // côté application par refreshContainerSpanForKey).
    const TimeRange auxRange;

    const int numChannels;
    const size_t auxNodeID;
    // Latence déclarée = celle du nœud de contenu auquel ce retour sera sommé. @see la doc.
    const int referenceLatency;

    // Patch 0039 — les envois sur le PONT. Chaque lecteur lit l'anneau du tap d'un envoi, `delay`
    // échantillons en arrière, et la somme se fait ici. `outputLatency` = la latence X partagée par le
    // groupe (>= referenceLatency) : c'est elle que ce nœud déclare, et celle qui décale la fenêtre.
    struct BridgeReaderState
    {
        int index = 0;
        BridgeBuild::ReaderPlan plan;
        BridgeBuild::Counters* counters = nullptr;
    };

    std::shared_ptr<BridgeBuild> bridge;
    std::vector<BridgeReaderState> bridgeReaders;
    juce::AudioBuffer<float> bridgeScratch;     // 2 canaux, dimensionné dans prepareToPlay
    const int outputLatency;
};


} // namespace tracktion::inline engine
