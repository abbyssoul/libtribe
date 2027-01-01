/*
*  Copyright 2019 Ivan Ryabov
*
*  Licensed under the Apache License, Version 2.0 (the "License");
*  you may not use this file except in compliance with the License.
*  You may obtain a copy of the License at
*
*      http://www.apache.org/licenses/LICENSE-2.0
*
*  Unless required by applicable law or agreed to in writing, software
*  distributed under the License is distributed on an "AS IS" BASIS,
*  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
*  See the License for the specific language governing permissions and
*  limitations under the License.
*/
/*******************************************************************************
 * libtribe: Partial-View SWIM + Lifeguard Sans-IO Engine
 *	@file		tribe/tribe.hpp
 *	@brief		Deterministic, zero-hot-path-allocation Sans-IO cluster membership engine
 ******************************************************************************/
#pragma once
#ifndef TRIBE_TRIBE_HPP
#define TRIBE_TRIBE_HPP

#include "tribe/protocol/gossip.hpp"
#include "tribe/protocol/seal.hpp"
#include "tribe/tribeModel.hpp"

#include <solace/arrayView.hpp>
#include <solace/inplaceVector.hpp>
#include <solace/memoryManager.hpp>
#include <solace/optional.hpp>
#include <solace/result.hpp>
#include <solace/vector.hpp>

#include <cstddef>  // std::size_t
#include <variant>


namespace tribe {

/// Directive instructing the driver to serialize and transmit a datagram.
struct SendDatagram {
	Address destination{};
	Message message{};
};

/// Output directive produced by TribeEngine for the driver to execute.
using Directive = std::variant<SendDatagram>;


//---------------------------------------------------------------------------
// Membership lifecycle events emitted to the driver
//---------------------------------------------------------------------------

struct PeerJoined {
	NodeInfo node{};
	Address  address{};
};

struct PeerSuspected {
	NodeInfo       node{};
	Solace::uint32 confirmations{0};
};

struct PeerRefuted {
	NodeInfo node{};
};

struct PeerDead {
	NodeInfo node{};
};

struct PeerLeft {
	NodeInfo node{};
};

struct PeerRemoved {
	NodeID id{};
};

struct SelfRefuted {
	Solace::uint64 newIncarnation{0};
};

/// A node that this one wanted to join has refused it, because the two clocks differ by too much.
struct ClockRefused {
	Address       by{};
	Solace::int64 aheadMs{0};  ///< How far the clock here is ahead of that one. Negative: behind. 0: not known.
};

using MembershipEvent = std::variant<PeerJoined,
									 PeerSuspected,
									 PeerRefuted,
									 PeerDead,
									 PeerLeft,
									 PeerRemoved,
									 SelfRefuted,
									 ClockRefused>;


/// Fixed-capacity inline output of a single engine step (never allocates).
/// If there is more to do than fits, TribeEngine::nextDeadlineMs() is due at once, and onTick() goes on with the rest.
struct StepOutput {
	static constexpr std::size_t MaxDirectives = 32;

	/// Not defaulted, and the lists have no initializer: otherwise `StepOutput{}` clears all of its 29 KB, for each
	/// datagram.
	StepOutput() noexcept {}

	/// One message can tell of the sender's return, and with each rumor of a peer that is dead and removed.
	static constexpr std::size_t MaxEvents     = (2 * Gossip::MaxGossipPerPacket) + 2;

	/// Outbound directives (datagrams to send).
	Solace::InplaceVector<Directive, MaxDirectives>     directives;
	Solace::InplaceVector<MembershipEvent, MaxEvents>   events;
	/// Directives and events that did not fit. This is a fault of the engine: it should stop before.
	Solace::uint32                                      lost{0};
};


/// What an engine did since it was made. The numbers only grow.
struct EngineCounters {
	Solace::uint64 probes{0};            ///< Peers that were probed in their turn.
	Solace::uint64 probesUnanswered{0};  ///< Of these, no answer came in time, so others were asked to probe.
	Solace::uint64 probesFailed{0};      ///< Of these, nobody got an answer.
	Solace::uint64 probesLate{0};        ///< Of the unanswered, the peer itself answered later. So it is slow, or we are.
	Solace::uint64 requestsIgnored{0};   ///< Requests to probe for others that were too old. Something is overloaded.
	Solace::uint64 joined{0};            ///< Peers that were added to the view.
	Solace::uint64 suspected{0};         ///< Peers that became suspects, because of a probe or a rumor.
	Solace::uint64 refuted{0};           ///< Suspects that turned out to be alive.
	Solace::uint64 died{0};              ///< Peers of the view that were declared dead, here or by others.
	Solace::uint64 left{0};              ///< Peers of the view that left the cluster.
	Solace::uint64 released{0};          ///< Peers that are alive, but were given up to make room, by either side.
	Solace::uint64 selfRefuted{0};       ///< How often others took this node for dead or suspected it.
	Solace::uint64 joinsSentOn{0};       ///< Newcomers that were told to ask another node, or nobody.
	Solace::uint64 untrusted{0};         ///< Messages without proof that the sender belongs to the cluster.
	Solace::uint64 fromFuture{0};        ///< Generations that were ignored, as they lie in the future: a clock is wrong.
	Solace::uint64 misdirected{0};       ///< Messages for another node: recorded, or its address is a wrong one.
	Solace::uint64 notAsked{0};          ///< Answers that nobody asked for: too late, or recorded.
	Solace::uint64 rumorsDisplaced{0};   ///< Rumors that made room for newer ones before they were sent often enough.
	Solace::uint64 outputLost{0};        ///< Sum of StepOutput::lost. Anything but 0 is a fault of the engine.
};


/// How an engine is doing. See TribeEngine::stats().
struct EngineStats {
	EngineCounters counters{};
	Solace::uint32 members{0};
	Solace::uint32 suspects{0};       ///< Members that did not answer, and may be dead.
	Solace::uint32 seeds{0};          ///< Addresses that could be asked to become a peer.
	Solace::uint32 rumorsWaiting{0};  ///< Rumors that are still sent along.
	Solace::uint32 tombstones{0};     ///< Peers that are remembered as gone.
	Solace::uint8  localHealthMultiplier{0};  ///< 0: healthy. The higher, the slower is this node itself.
};


/// Anti-zombie tombstone entry rejecting stale rumors for recently departed/dead peers.
struct TombstoneEntry {
	NodeID         id{};
	Solace::uint64 incarnation{0};
	TimestampMs    expiresAtMs{0};
};

/// Piggybacked dissemination queue entry ordered by fewest transmissions first.
struct GossipQueueEntry {
	GossipItem     item{};
	Solace::uint16 txCount{0};
	Solace::uint16 maxTx{0};
};

/// In-flight direct/indirect probe state tracked by the local failure detector.
struct PendingProbe {
	static constexpr std::size_t MaxHelpers = 8;  ///< MembershipSettings::indirectProbeCount has no effect above this.

	bool                                                        active{false};
	bool                                                        indirectPhase{false};
	bool                                                        isAlone{false};  ///< No helpers were asked, to spare them.
	Solace::uint32                                              seqNo{0};
	NodeID                                                      targetId{};
	Address                                                     targetAddress{};
	TimestampMs                                                 deadlineMs{0};
	/// Helpers that were asked and did not answer yet. Only they can answer, and only once.
	Solace::InplaceVector<NodeID, MaxHelpers>                   helpers{};
	Solace::InplaceVector<Address, Gossip::MaxSamplesPerPacket> sentSamples{};
};

/// In-flight indirect probe relay request being serviced for another peer.
struct PendingRelay {
	Solace::uint32 originSeqNo{0};
	Solace::uint32 localSeqNo{0};
	NodeID         originId{};
	Address        originAddress{};
	NodeID         targetId{};
	TimestampMs    deadlineMs{0};
};


/**
 * Sans-IO Partial-View SWIM + Lifeguard cluster membership engine.
 *
 * Design invariants:
 *  - Move-only; all dynamic tables are allocated once upfront via makeTribeEngine().
 *  - Hot-path operations (onMessage, onTick, addSeed, leave, nextDeadlineMs) never allocate.
 *  - Deterministic: all timestamps come from the driver and all randomness from a seeded SplitMix64 PRNG.
 *  - Partial-view: proactively fills up to targetPeers (<= maxPeers) from passive seeds while reserving
 *    (maxPeers - targetPeers) slots for incoming joins. A full node with headroom configured splits an edge for a
 *    newcomer; without headroom it redirects to the healthiest least-loaded peer.
 *  - Untrusted datagrams never change state, whatever id or address they carry. Only a ConnectRequest is answered,
 *    with a rejection.
 *  - Authenticated Pings (SenderTrust::ClusterMember) from non-members receive an Ack without mutating the view.
 *  - nextDeadlineMs() is never a time at which onTick() has nothing to do, so a driver can sleep until then.
 */
class TribeEngine {
public:
	static constexpr std::size_t MaxPendingRelays = 16;
	static constexpr std::size_t MaxOwnAddresses  = 4;
	static constexpr Solace::uint32 MaxRemindersPerProbe = 2;  ///< Suspects that are asked again at a time.
	static constexpr Solace::uint32 RoundsToCheckADeath  = 3;  ///< Time for a peer to answer if its death is doubted.
	static constexpr Solace::uint32 AsksPerAnswer = 1;     ///< Gained with each answer in time, in tenths of an ask.
	/// Other holders are only told while a step has fewer datagrams than this. The rest is for answers and probes.
	static constexpr std::size_t MaxDirectivesWithNews = StepOutput::MaxDirectives / 2;

	constexpr TribeEngine() noexcept = default;

	TribeEngine(TribeEngine const&) = delete;
	TribeEngine& operator= (TribeEngine const&) = delete;

	TribeEngine(TribeEngine&& rhs) noexcept
		: _model{Solace::mv(rhs._model)}
		, _tombstones{Solace::mv(rhs._tombstones)}
		, _gossipQueue{Solace::mv(rhs._gossipQueue)}
		, _probeRing{Solace::mv(rhs._probeRing)}
		, _relays{Solace::mv(rhs._relays)}
		, _bootstraps{Solace::mv(rhs._bootstraps)}
		, _asking{rhs._asking}
		, _splits{rhs._splits}
		, _pendingProbe{rhs._pendingProbe}
		, _selfAddress{rhs._selfAddress}
		, _rngState{rhs._rngState}
		, _nextProbeAtMs{rhs._nextProbeAtMs}
		, _probeCursor{rhs._probeCursor}
		, _seqCounter{rhs._seqCounter}
		, _nextSuspicion{rhs._nextSuspicion}
		, _localHealthMultiplier{rhs._localHealthMultiplier}
		, _asksLeft{rhs._asksLeft}
		, _leaving{rhs._leaving}
		, _hasFilled{rhs._hasFilled}
		, _farewell{rhs._farewell}
		, _ownAddresses{rhs._ownAddresses}
		, _clock{rhs._clock}
		, _counters{rhs._counters}
	{}

	TribeEngine& operator= (TribeEngine&& rhs) noexcept { return swap(rhs); }

	TribeEngine(TribeModel&& model,
				Address selfAddress,
				Solace::Vector<TombstoneEntry>&& tombstones,
				Solace::Vector<GossipQueueEntry>&& gossipQueue,
				Solace::Vector<NodeID>&& probeRing,
				Solace::Vector<Address>&& bootstraps,
				Solace::uint64 rngSeed) noexcept;

	TribeEngine& swap(TribeEngine& rhs) noexcept;

	[[nodiscard]] TribeModel const& model() const noexcept { return _model; }
	[[nodiscard]] NodeInfo          self() const noexcept { return _model.self(); }
	[[nodiscard]] Address const&    selfAddress() const noexcept { return _selfAddress; }
	[[nodiscard]] Solace::uint8     localHealthMultiplier() const noexcept { return _localHealthMultiplier; }
	[[nodiscard]] bool              isLeaving() const noexcept { return _leaving; }

	[[nodiscard]] Solace::ArrayView<TombstoneEntry const>   tombstones() const noexcept { return _tombstones.view(); }
	[[nodiscard]] Solace::ArrayView<GossipQueueEntry const> gossipQueue() const noexcept { return _gossipQueue.view(); }
	[[nodiscard]] Solace::ArrayView<Address const>          bootstraps() const noexcept { return _bootstraps.view(); }

	/// Numbers for monitoring. This looks at all members to count the suspects: ask every few seconds, not in each step.
	[[nodiscard]] EngineStats stats() const noexcept;

	/// Effective probe period T_probe * (1 + LHM).
	[[nodiscard]] Solace::uint64 effectiveProbeIntervalMs() const noexcept;

	/// Effective probe ACK timeout T_ack * (1 + LHM).
	[[nodiscard]] Solace::uint64 effectiveAckTimeoutMs() const noexcept;

	/// Earliest monotonic timestamp at which the driver should invoke onTick(), or none if completely idle.
	/// It has already come if the last step had no room for all there was to do.
	[[nodiscard]] Solace::Optional<TimestampMs> nextDeadlineMs() const noexcept;

	/**
	 * Tell the time of day. Call it once before the first step, and again now and then: clocks drift and get corrected.
	 *
	 * Generations are times, so one that is more than MembershipSettings::maxClockSkewMs ahead of this clock is not true, and
	 * is ignored. Otherwise a single wrong claim could raise the generation of a node so far that nobody believes it again.
	 * Without a clock, this can not be checked.
	 * A node without peers whose own generation lies in the future takes a new one: it started with a wrong clock.
	 * @param nowMs Monotonic time, as for onTick().
	 * @param wallMs Milliseconds since 1970 at the same moment.
	 */
	void setClock(TimestampMs nowMs, Solace::uint64 wallMs) noexcept;

	/// Add an ephemeral candidate seed endpoint to the passive view.
	[[nodiscard]] Solace::Result<void, Error>
	addSeed(Address const& address, TimestampMs nowMs = 0) noexcept;

	/// Register a persistent operator-configured bootstrap endpoint.
	/// Never permanently forgotten on join promotion or retry exhaustion; asked again with capped
	/// exponential backoff while active peers are below targetPeers. Otherwise it only gets the Ping of
	/// @c MembershipSettings::bootstrapCheckMs now and then.
	[[nodiscard]] Solace::Result<void, Error>
	addBootstrap(Address const& address, TimestampMs nowMs = 0) noexcept;

	/// Others reach this node at @p address as well, such as through a load balancer. A request to join that was sent to
	/// an address that is none of its own is ignored: it could be the recording of a request to another node.
	[[nodiscard]] Solace::Result<void, Error>
	addOwnAddress(Address const& address) noexcept;

	/**
	 * Process a datagram that Seal has opened.
	 *
	 * Somebody may have recorded it, and sends it again. So a message only has an effect if it was meant for this node, and if
	 * it is not older than what it would undo. The address of a newcomer is the one that it has signed, and not @p srcAddress.
	 */
	[[nodiscard]] Solace::Result<StepOutput, Error>
	onMessage(TimestampMs nowMs, Address const& srcAddress, Opened const& opened) noexcept;

	/// Process a message that was not opened by Seal. Whatever protects it has to keep recordings away as well.
	/// Process an incoming decoded protocol message from @p srcAddress at monotonic time @p nowMs.
	[[nodiscard]] Solace::Result<StepOutput, Error>
	onMessage(TimestampMs nowMs,
			  Address const& srcAddress,
			  Message const& message,
			  SenderTrust trust = SenderTrust::ClusterMember) noexcept;

	/// Advance timers (probes, indirect PingReq, relay NACKs, Dogpile suspicions, seed retries, tombstones).
	[[nodiscard]] Solace::Result<StepOutput, Error>
	onTick(TimestampMs nowMs) noexcept;

	/// Initiate graceful departure, emitting LeaveMessage datagrams to active peers.
	/// One step does not reach all peers of a larger view: call onTick() until nextDeadlineMs() is none.
	[[nodiscard]] Solace::Result<StepOutput, Error>
	leave(TimestampMs nowMs) noexcept;

private:
	/// When a message was sent, if Seal has checked that. Later messages of a sender have a higher one.
	using Stamp = Solace::Optional<Solace::uint64>;

	Solace::Result<StepOutput, Error>
	process(TimestampMs nowMs,
			Address const& srcAddress,
			Message const& message,
			SenderTrust trust,
			Stamp stamp) noexcept;
	/// True if this node is the receiver that @p message names.
	bool isMeantForUs(Message const& message, bool isSealed) const noexcept;
	bool isOwnAddress(Address const& address) const noexcept;
	void refuseNewcomer(ConnectRequest const& req,
						Address const& address,
						JoinRefusal reason,
						StepOutput& out) const noexcept;

	/// Remember which message has made the link to a peer.
	void noteLink(NodeID id, Stamp stamp) noexcept;
	/// Note that a peer lives, unless the message may be a recording. @p isAnswer: it answers a question of this node.
	static void noteSignOfLife(Peer& peer, bool isAnswer, TimestampMs nowMs, Stamp stamp) noexcept;
	/// Note when a message of @p peer was sent.
	/// @return How much longer it took than the fastest one. Overload makes messages wait.
	static TimestampMs noteLag(Peer& peer, TimestampMs nowMs, Stamp stamp) noexcept;
	/// Note that the probe under way was answered. @p isDirect: by the peer itself, not through a helper.
	void noteAnswer(bool isDirect) noexcept;

	Solace::uint64 nextRandom() noexcept;
	Solace::uint64 jitterDelayMs(Solace::uint64 baseMs) noexcept;
	SeedToken      generateToken() noexcept;
	Solace::uint16 gossipRetransmitLimit() const noexcept;
	TimestampMs    computeSuspicionTimeoutMs(Solace::uint32 confirmations) const noexcept;
	void           adjustLhm(int delta) noexcept;

	Solace::Optional<Solace::uint64> findTombstoneGeneration(NodeID id) const noexcept;
	/// True if no clock in the cluster can have given a node this generation yet.
	bool isFromFuture(Solace::uint64 gen, TimestampMs nowMs) const noexcept;
	bool isTombstoned(NodeID id, Solace::uint64 gen) const noexcept;
	void recordTombstone(NodeID id, Solace::uint64 gen, TimestampMs nowMs) noexcept;
	void eraseTombstone(NodeID id, Solace::uint64 gen) noexcept;
	void pruneTombstones(TimestampMs nowMs) noexcept;
	void emitTombstoneCatchup(Address const& dest,
							  NodeID targetId,
							  Solace::uint64 tombGen,
							  StepOutput& out) noexcept;

	bool isBootstrap(Address const& address) const noexcept;
	/// Ask an entry point again without waiting for long.
	void askBootstrapSoon(TimestampMs nowMs) noexcept;
	Solace::uint32 longestBootstrapBackoffMs() const noexcept;
	/// Ask up to @p wanted entry points that are not in the view, those that were not asked for the longest time first.
	void askBootstraps(Solace::uint32 wanted, TimestampMs nowMs, StepOutput& out) noexcept;
	/// Ask an entry point if it is time. To be called while more peers are wanted.
	void advanceBootstraps(TimestampMs nowMs, StepOutput& out) noexcept;
	/// Ask an entry point for its peers now and then, and link to one of them, whatever the size of the view.
	/// Nodes that only know each other would never notice that they are not in the cluster any more.
	void advanceCheck(TimestampMs nowMs, StepOutput& out) noexcept;
	void scheduleCheck(TimestampMs nowMs) noexcept;
	bool isCheckWanted() const noexcept;
	/// To be called when the view got a peer. @p wasEmpty tells if this is the first one.
	void noteNewPeer(bool wasEmpty, TimestampMs nowMs) noexcept;

	void enqueueGossip(GossipItem const& item) noexcept;
	GossipList packGossip(Solace::Optional<NodeID> buddyTarget = Solace::none) noexcept;
	SampleList packSample(Solace::Optional<NodeID> excludeId = Solace::none,
						  bool preferActive = false,
						  Solace::InplaceVector<Address, Gossip::MaxSamplesPerPacket>* outSentSeeds = nullptr) noexcept;

	void mergeSamples(
			SampleList const& samples,
			TimestampMs nowMs,
			Solace::InplaceVector<Address, Gossip::MaxSamplesPerPacket> const* swapVictims = nullptr) noexcept;
	void applyGossip(GossipList const& gossip,
					 TimestampMs nowMs,
					 StepOutput& out) noexcept;

	/// Remember who else has @p id in its view: the peers of its own that it names in @p sample.
	void noteOtherHolders(NodeID id, SampleList const& sample, TimestampMs nowMs) noexcept;
	/// Tell the other holders of @p peer at once. Gossip only goes to our own peers, and few of them know it.
	/// A node that is slow itself does not: it takes healthy peers for dead, and would be believed at once. Neither does
	/// one whose view was never full: joining keeps its peers busy, or it holds the whole cluster, and gossip will do.
	void tellOtherHolders(Peer const& peer, GossipItem const& news, StepOutput& out) noexcept;
	/// True if there is reason to ask @p peer itself before believing others that it is dead.
	bool isDeathDoubtful(Peer const& peer, TimestampMs nowMs) const noexcept;
	/// Handle a rumor that a peer is dead.
	void hearOfDeath(GossipItem const& rumor, TimestampMs nowMs, StepOutput& out) noexcept;
	/// Stop tracking a peer that is alive: no tombstone and no rumor.
	void releasePeer(NodeID id, StepOutput& out) noexcept;
	/// Pick a random alive active-view member's address (excluding @p excludeId), or empty if none.
	Address pickRandomAliveMemberAddress(Solace::Optional<NodeID> excludeId = Solace::none) noexcept;
	/// Take one from the budget of maxSplitsPerSecond, if it is not used up.
	bool mayEdgeBeSplit(TimestampMs nowMs) noexcept;
	/// Let go of a random live peer, so that @p newcomer can take its place. None if the view has no headroom.
	Solace::Optional<PeerSample> splitEdgeFor(Address const& newcomer, TimestampMs nowMs, StepOutput& out) noexcept;

	void rebuildProbeRing() noexcept;
	/// The suspect that was asked least often and, of several, has the least time left.
	Solace::Optional<MemberEntry&> leastAskedSuspect() noexcept;
	/// Ping suspects that did not answer yet, besides the probe of this round.
	void remindSuspects(StepOutput& out) noexcept;
	Solace::Optional<NodeID> nextProbeTarget() noexcept;
	void markPeerSuspected(NodeID id, NodeID accuserId, TimestampMs nowMs, StepOutput& out) noexcept;
	/// A probe of @p id failed: suspect it, and tell others.
	void suspectAfterProbe(NodeID id, TimestampMs nowMs, StepOutput& out) noexcept;
	/// Tell of the newer incarnation of a peer, if @p rumor is about an earlier one.
	void answerFor(GossipItem const& rumor, Peer const& peer) noexcept;
	void markPeerDeadOrLeft(NodeID id,
							Solace::uint64 gen,
							bool voluntaryLeave,
							TimestampMs nowMs,
							StepOutput& out) noexcept;

	void handleConnectRequest(ConnectRequest const& req,
							  Address const& srcAddress,
							  TimestampMs nowMs,
							  Stamp stamp,
							  StepOutput& out) noexcept;
	void handleConnectAck(ConnectResponseAck const& ack,
						  Address const& srcAddress,
						  TimestampMs nowMs,
						  Stamp stamp,
						  StepOutput& out) noexcept;
	void handleConnectRedirect(ConnectResponseRedirect const& redir,
							   Address const& srcAddress,
							   TimestampMs nowMs) noexcept;
	void handleConnectRejected(ConnectResponseRejected const& rejected,
							   TimestampMs nowMs,
							   Stamp stamp,
							   StepOutput& out) noexcept;
	void handlePing(PingMessage const& ping,
					Address const& srcAddress,
					TimestampMs nowMs,
					Stamp stamp,
					StepOutput& out) noexcept;
	void handlePingRequest(PingRequestMessage const& req,
						   Address const& srcAddress,
						   TimestampMs nowMs,
						   Stamp stamp,
						   StepOutput& out) noexcept;
	void handleAck(AckMessage const& ack,
				   bool isDirect,
				   TimestampMs nowMs,
				   Stamp stamp,
				   StepOutput& out) noexcept;
	void handleRelayedAck(RelayedAckMessage const& ack, TimestampMs nowMs, StepOutput& out) noexcept;
	void handleNack(NackMessage const& nack) noexcept;
	/// Note that @p helper has answered the probe under way. False if it was not asked, or has answered already.
	bool takeHelper(Solace::uint32 seqNo, NodeID targetId, NodeID helper) noexcept;
	void handleLeave(LeaveMessage const& leaveMsg, TimestampMs nowMs, Stamp stamp, StepOutput& out) noexcept;
	void handleDisconnect(DisconnectMessage const& msg,
						  Address const& srcAddress,
						  TimestampMs nowMs,
						  Stamp stamp,
						  StepOutput& out) noexcept;
	void handleBroadcast(BroadcastMessage const& bcast,
						 Address const& srcAddress,
						 TimestampMs nowMs) noexcept;

	void advancePendingProbe(TimestampMs nowMs, StepOutput& out) noexcept;
	void advancePendingRelays(TimestampMs nowMs, StepOutput& out) noexcept;
	/// Tell of a new or earlier deadline of a suspect.
	void noteSuspicion(NodeID id, TimestampMs deadlineMs) noexcept;
	/// Find the next deadline of a suspect again, if that suspicion is over. To be called after all that may end one.
	void refreshNextSuspicion() noexcept;
	/// Declare suspects dead whose time is over, as many as the step has room for.
	void advanceSuspicions(TimestampMs nowMs, StepOutput& out) noexcept;
	/// Tell peers that this node leaves, as many as the step has room for.
	void advanceFarewell(StepOutput& out) noexcept;
	/// Number of ConnectRequests whose answer can still arrive in time.
	Solace::uint32 countRequestsUnderWay(TimestampMs nowMs) const noexcept;
	void sendConnectRequest(SeedEntry& entry, TimestampMs nowMs, StepOutput& out) noexcept;
	void advanceSeedJoins(TimestampMs nowMs, StepOutput& out) noexcept;
	void startNextProbe(TimestampMs nowMs, StepOutput& out) noexcept;

private:
	/// The suspicion that ends first.
	struct SuspicionDeadline {
		NodeID      id{};
		TimestampMs deadlineMs{0};
	};

	/// When to ask which entry point.
	struct BootstrapState {
		Solace::Vector<Address>::size_type cursor{0};         ///< The one that was asked last.
		Solace::uint32                     backoffMs{0};      ///< Last delay, 0 before the first request.
		TimestampMs                        nextAtMs{0};       ///< Earliest time of a request while peers are wanted.
		bool                               all{false};        ///< The next time, ask all of them.
		TimestampMs                        nextCheckAtMs{0};  ///< Time of the next Ping to an entry point.
		Solace::uint32                     checkSeqNo{0};     ///< Of that Ping while its Ack is due, or 0.
	};

	/// What is left of maxSplitsPerSecond.
	struct SplitBudget {
		Solace::uint64 left{0};  ///< In thousandths of a split.
		TimestampMs    atMs{0};
	};

	/// Who does not know yet that this node leaves.
	struct Farewell {
		Solace::uint32 waiting{0};  ///< The first members, as many as this.
		TimestampMs    sinceMs{0};
	};

	TribeModel                                           _model;
	Solace::Vector<TombstoneEntry>                       _tombstones;
	Solace::Vector<GossipQueueEntry>                     _gossipQueue;
	Solace::Vector<NodeID>                               _probeRing;
	Solace::InplaceVector<PendingRelay, MaxPendingRelays> _relays{};
	Solace::Vector<Address>                               _bootstraps;  ///< In random order
	BootstrapState                                        _asking{};
	SplitBudget                                           _splits{};
	PendingProbe                                          _pendingProbe{};
	Address                                              _selfAddress{};
	Solace::uint64                                       _rngState{0x9e3779b97f4a7c15ULL};
	TimestampMs                                          _nextProbeAtMs{0};
	Solace::Vector<NodeID>::size_type                    _probeCursor{0};
	Solace::uint32                                       _seqCounter{0};
	Solace::Optional<SuspicionDeadline>                   _nextSuspicion{};
	Solace::uint8                                        _localHealthMultiplier{0};
	Solace::uint32                                       _asksLeft{0};  ///< Of helpers, in tenths.
	bool                                                 _leaving{false};
	bool                                                 _hasFilled{false};  ///< Had targetPeers since it was empty.
	Farewell                                             _farewell{};
	Solace::InplaceVector<Address, MaxOwnAddresses>      _ownAddresses{};  ///< Besides _selfAddress
	Solace::Optional<Solace::uint64>                     _clock{};  ///< Milliseconds since 1970 at monotonic time 0.
	EngineCounters                                       _counters{};
};


inline void
swap(TribeEngine& lhs, TribeEngine& rhs) noexcept {
	lhs.swap(rhs);
}


/**
 * Allocate and construct a fixed-capacity TribeEngine using @p memManager.
 * @param memManager Memory manager used once upfront for all fixed tables.
 * @param self Local node identity and starting incarnation.
 * @param selfAddress Advertised local endpoint (included in Alive refutation gossip).
 * @param settings Partial-view capacity and Lifeguard tuning parameters.
 * @param rngSeed Caller-provided deterministic PRNG seed.
 * @return Constructed TribeEngine or an allocation error.
 */
[[nodiscard]]
Solace::Result<TribeEngine, Error>
makeTribeEngine(Solace::MemoryManager& memManager,
				NodeInfo self,
				Address selfAddress,
				MembershipSettings const& settings = {},
				Solace::uint64 rngSeed = 1) noexcept;

/// Convenience factory using Solace::getSystemHeapMemoryManager().
[[nodiscard]]
Solace::Result<TribeEngine, Error>
makeTribeEngine(NodeInfo self,
				Address selfAddress,
				MembershipSettings const& settings = {},
				Solace::uint64 rngSeed = 1) noexcept;

}  // End of namespace tribe
#endif  // TRIBE_TRIBE_HPP
