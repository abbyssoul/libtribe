/*
*  Copyright 2026 Ivan Ryabov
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
 * libtribe: Many real peers in one process
 *	@file		test/scale/tribe_swarm.cpp
 *	@brief		Runs thousands of TribeEngines, each with its own UDP socket, as a part of a cluster on several computers
 ******************************************************************************/
#include "tribe/protocol/seal.hpp"
#include "tribe/tribe.hpp"

#include <clime/parser.hpp>
#include <solace/byteReader.hpp>
#include <solace/byteWriter.hpp>
#include <solace/memoryManager.hpp>
#include <solace/output_utils.hpp>
#include <solace/version.hpp>

#include <linux/sock_diag.h>
#include <netinet/in.h>
#include <sys/epoll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <variant>
#include <vector>


using namespace Solace;
using namespace tribe;


namespace /* anonymous */ {

/// The ids here are the numbers of the peers.
uint32
numberOf(NodeID id) noexcept {
	return static_cast<uint32>(id.low);
}

using Clock = std::chrono::steady_clock;

Version const         AppVersion{0, 1, 0};
constexpr std::size_t MaxDatagramSize = Gossip::MaxMessageSize;
constexpr std::size_t BatchSize       = 32;
constexpr TimestampMs TickMs          = 10;
constexpr TimestampMs Never           = std::numeric_limits<TimestampMs>::max();
/// Entry points and peers with large views get ids below this one, and never die.
constexpr uint32 FirstMortalId = 1000;
/// Views that a thread looks through for one report: all of them would take longer than the work that is measured.
constexpr uint64 MaxLinksChecked = 100000;

std::atomic<bool> stopAsked{false};


struct Options {
	StringView bind{"127.0.0.1:10000"};
	StringView device{};
	StringView bootstraps{};
	StringView clusterSecret{};
	uint32     firstId{FirstMortalId};
	uint32     peers{100};
	uint32     threads{1};
	uint32     receiveBuffer{0};
	uint64     startAt{0};
	uint32     joinSeconds{10};
	uint32     seconds{60};
	uint32     reportEvery{5};
	float64    kill{0};
	uint32     killAt{30};
	uint32     maxTracked{200000};
	uint32     minFreeMiB{2048};
	bool       listDeaths{false};

	MembershipSettings membership{.clusterId = GroupID{.value = 42}};
};


/// Everything that is added up between two reports, or since the start.
struct Sums {
	uint64 received{0};
	uint64 receivedBytes{0};
	uint64 sent{0};
	uint64 sentBytes{0};
	uint64 joinMessages{0};    ///< Sent: requests, their answers, and Disconnect.
	uint64 notSent{0};
	uint64 invalid{0};
	uint64 suspected{0};       ///< Running peers that were suspected. Reported up to 16 for each step of an engine.
	uint64 falseDeaths{0};     ///< Running peers that were declared dead.
	uint64 falseHubDeaths{0};  ///< Of these, entry points and peers with large views.
	uint64 deathsFound{0};
	uint64 refuted{0};
	uint64 engineNanoseconds{0};
	uint64 ticks{0};
	TimestampMs worstDelayMs{0};  ///< Longest time that a deadline had passed when its engine got to know.

	void add(Sums const& other) noexcept {
		received += other.received;
		receivedBytes += other.receivedBytes;
		sent += other.sent;
		sentBytes += other.sentBytes;
		joinMessages += other.joinMessages;
		notSent += other.notSent;
		invalid += other.invalid;
		suspected += other.suspected;
		falseDeaths += other.falseDeaths;
		falseHubDeaths += other.falseHubDeaths;
		deathsFound += other.deathsFound;
		refuted += other.refuted;
		engineNanoseconds += other.engineNanoseconds;
		ticks += other.ticks;
		worstDelayMs = std::max(worstDelayMs, other.worstDelayMs);
	}
};


struct State {
	uint64 up{0};
	uint64 joined{0};
	uint64 links{0};
	uint64 smallestView{std::numeric_limits<uint64>::max()};
	uint64 largestView{0};
	uint64 linksChecked{0};
	uint64 deadLinks{0};  ///< Of those checked, links to peers that were killed.
	uint64 suspects{0};   ///< Of those checked, links to suspected peers that run.
	uint64 hubLinks{0};   ///< Of those checked, links to entry points and peers with large views.
	uint64 entryDrops{0};    ///< Datagrams that found the sockets of entry points full, since the start.
	uint64 leastHealthy{0};  ///< Highest local health multiplier.
	// Messages that were understood but had no effect, since the start. Any but the last means a wrong setup.
	uint64 wrongTime{0};     ///< The clocks of two computers differ by too much.
	uint64 fromFuture{0};    ///< The same, of a peer that started there.
	uint64 misdirected{0};   ///< For another peer: an address is a wrong one.
	uint64 notAsked{0};      ///< Answers that came too late.

	void add(State const& other) noexcept {
		up += other.up;
		joined += other.joined;
		links += other.links;
		smallestView = std::min(smallestView, other.smallestView);
		largestView  = std::max(largestView, other.largestView);
		linksChecked += other.linksChecked;
		deadLinks += other.deadLinks;
		suspects += other.suspects;
		hubLinks += other.hubLinks;
		entryDrops += other.entryDrops;
		leastHealthy = std::max(leastHealthy, other.leastHealthy);
		wrongTime += other.wrongTime;
		fromFuture += other.fromFuture;
		misdirected += other.misdirected;
		notAsked += other.notAsked;
	}
};


struct PeerSlot {
	TribeEngine engine{};
	TimestampMs startAtMs{0};
	uint32      id{0};
	int         descriptor{-1};
	bool        started{false};
};


constexpr uint64
mix(uint64 value) noexcept {
	value += 0x9e3779b97f4a7c15ULL;
	value = (value ^ (value >> 30U)) * 0xbf58476d1ce4e5b9ULL;
	value = (value ^ (value >> 27U)) * 0x94d049bb133111ebULL;

	return value ^ (value >> 31U);
}


sockaddr_in
toSocketAddress(Address const& address) noexcept {
	sockaddr_in result{};
	result.sin_family = AF_INET;
	result.sin_port   = htons(address.port);
	std::memcpy(&result.sin_addr.s_addr, address.bytes, Address::IPv4Length);

	return result;
}


Address
fromSocketAddress(sockaddr_in const& address) noexcept {
	std::array<uint8, Address::IPv4Length> bytes{};
	std::memcpy(bytes.data(), &address.sin_addr.s_addr, bytes.size());

	return makeIPv4Address(bytes[0], bytes[1], bytes[2], bytes[3], ntohs(address.sin_port));
}


/// First number in a file of /proc, or none if there is no such file.
Optional<uint64>
readNumber(char const* path) {
	std::ifstream file{path};
	uint64        value = 0;

	return (file >> value) ? Optional<uint64>{value} : none;
}


/// Value in KiB of a line such as "VmRSS:   123 kB".
uint64
readKiB(char const* path, std::string const& name) {
	std::ifstream file{path};
	std::string   line;
	while (std::getline(file, line)) {
		if (line.starts_with(name)) {
			return std::strtoull(line.c_str() + name.size(), nullptr, 10);
		}
	}

	return 0;
}


/// Datagrams that the kernel dropped, of all programs on this computer: their socket had no room.
uint64
readKernelDrops() {
	std::ifstream file{"/proc/net/snmp"};
	std::string   names;
	std::string   values;
	while (std::getline(file, names)) {
		if (!names.starts_with("Udp:") || !std::getline(file, values)) {
			continue;
		}
		std::istringstream nameStream{names};
		std::istringstream valueStream{values};
		std::string        name;
		std::string        value;
		while (nameStream >> name && valueStream >> value) {
			if (name == "RcvbufErrors") {
				return std::strtoull(value.c_str(), nullptr, 10);
			}
		}
	}

	return 0;
}


std::vector<Address>
parseAddresses(StringView list) {
	std::vector<Address> result;
	std::istringstream   stream{std::string{list.data(), list.size()}};
	std::string          item;
	while (std::getline(stream, item, ',')) {
		auto address = tryParseAddress(StringView{item.data(), static_cast<StringView::size_type>(item.size())});
		if (!address || !(*address).isIPv4()) {
			throw std::invalid_argument{"not an IPv4 address: " + item};
		}
		result.push_back(*address);
	}

	return result;
}


std::size_t
engineMemory(Options const& options) noexcept {
	auto const& membership = options.membership;
	auto const  engine     = (std::size_t{membership.maxPeers} * (sizeof(MemberEntry) + sizeof(NodeID)))
			+ (2U * SlotIndex::cellsFor(membership.maxPeers) * sizeof(SlotIndex::Cell))
			+ (membership.maxSeeds * sizeof(SeedEntry)) + (membership.maxTombstones * sizeof(TombstoneEntry))
			+ (membership.maxGossipEntries * sizeof(GossipQueueEntry)) + (membership.maxBootstraps * sizeof(Address));

	return (static_cast<std::size_t>(options.peers) + 1U) * engine;
}


/// What all threads read and nobody changes.
struct Cluster {
	Options const&                     options;
	std::vector<Address>               bootstraps{};
	Seal                               seal;  ///< Each thread has a copy.
	std::chrono::system_clock::time_point start{};

	/// Time since all computers started together. All clocks have to be right.
	[[nodiscard]] TimestampMs now() const noexcept {
		auto const elapsed = std::chrono::system_clock::now() - start;

		return static_cast<TimestampMs>(
				std::max<int64_t>(0, std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()));
	}

	/// Every process knows who dies, without being told.
	[[nodiscard]] bool isMortal(uint32 id) const noexcept {
		return id >= FirstMortalId && static_cast<float64>(mix(id) >> 11U) * 0x1.0p-53 < options.kill;
	}

	[[nodiscard]] TimestampMs killAtMs() const noexcept { return TimestampMs{options.killAt} * 1000U; }
	[[nodiscard]] bool isDead(uint32 id, TimestampMs nowMs) const noexcept {
		return nowMs >= killAtMs() && isMortal(id);
	}
};


/// Datagrams that a socket had no room for.
uint64
readDrops(int descriptor) noexcept {
	std::array<uint32, SK_MEMINFO_VARS> values{};
	socklen_t                           size = sizeof(values);

	return (::getsockopt(descriptor, SOL_SOCKET, SO_MEMINFO, values.data(), &size) == 0) ? values[SK_MEMINFO_DROPS] : 0U;
}


/// How a peer got to know that another one in its view died. Times are since that death.
struct Finding {
	uint32                holder{0};
	uint32                dead{0};
	Optional<TimestampMs> suspectedMs{none};
	Optional<TimestampMs> foundMs{none};
	uint32                confirmations{0};  ///< Others that suspected it as well, as far as the holder knows.
	bool                  wasTold{false};    ///< The suspicion began with a rumor, and not with a probe of its own.
	bool                  isRumor{false};    ///< It heard of the death, and did not wait until the suspicion ran out.
};


/// One thread and its peers.
class Worker {
public:
	Worker(Cluster const& cluster, std::vector<PeerSlot>&& peers)
		: _cluster{cluster}
		, _seal{cluster.seal}
		, _peers{mv(peers)}
		, _due(_peers.size(), Never)
		, _epoll{::epoll_create1(EPOLL_CLOEXEC)} {
		if (_epoll < 0) {
			throw std::system_error{errno, std::generic_category(), "epoll_create1"};
		}
		for (std::size_t i = 0; i < _peers.size(); ++i) {
			epoll_event event{};
			event.events   = EPOLLIN;
			event.data.u64 = i;
			if (::epoll_ctl(_epoll, EPOLL_CTL_ADD, _peers[i].descriptor, &event) != 0) {
				throw std::system_error{errno, std::generic_category(), "epoll_ctl"};
			}
		}
		for (std::size_t i = 0; i < BatchSize; ++i) {
			_vectors[i]                  = iovec{.iov_base = _data[i].data(), .iov_len = _data[i].size()};
			_headers[i]                  = mmsghdr{};
			_headers[i].msg_hdr.msg_iov    = &_vectors[i];
			_headers[i].msg_hdr.msg_iovlen = 1;
			_headers[i].msg_hdr.msg_name   = &_sources[i];
		}
	}

	Worker(Worker const&) = delete;
	Worker& operator= (Worker const&) = delete;

	~Worker() {
		for (auto const& peer : _peers) {
			if (peer.descriptor >= 0) {
				::close(peer.descriptor);
			}
		}
		::close(_epoll);
	}

	void run() {
		std::array<epoll_event, 256> events{};
		TimestampMs                  nextTickMs  = 0;
		TimestampMs                  nextStateMs = 1000;
		while (!stopAsked.load(std::memory_order_relaxed)) {
			auto const count = ::epoll_wait(_epoll, events.data(), static_cast<int>(events.size()),
											static_cast<int>(TickMs));
			for (int i = 0; i < count; ++i) {
				receive(events[static_cast<std::size_t>(i)].data.u64);
			}

			auto const now = _cluster.now();
			if (now >= nextTickMs) {
				nextTickMs = now + TickMs;
				tick(now);
			}
			if (now >= nextStateMs) {
				nextStateMs = now + 1000;
				publish(now);
			}
		}
	}

	/// What happened since the last call. Can be called by another thread.
	void collect(Sums& sums, State& state) {
		std::lock_guard const lock{_mutex};
		sums.add(_published);
		_published = {};
		state.add(_state);
	}

	/// All links to peers that died, found or not. Only after run() has ended.
	[[nodiscard]] std::vector<Finding> findings() const {
		std::vector<Finding> result{};
		auto const           end = _cluster.now();
		for (auto const& [key, finding] : _findings) {
			if (finding.foundMs) {
				result.push_back(finding);
			}
		}
		for (auto const& peer : _peers) {
			if (!peer.started) {
				continue;
			}
			for (auto const& member : peer.engine.model().members()) {
				if (!_cluster.isDead(numberOf(member.id), end)) {
					continue;
				}
				auto const known = _findings.find(keyOf(peer.id, numberOf(member.id)));
				result.push_back((known != _findings.end() && !known->second.foundMs)
						? known->second
						: Finding{.holder = peer.id, .dead = numberOf(member.id)});
			}
		}

		return result;
	}

private:
	void receive(std::size_t index) {
		auto& peer = _peers[index];
		if (peer.descriptor < 0) {
			return;
		}
		// Peers with many messages must not keep the others waiting.
		for (int round = 0; round < 4; ++round) {
			for (auto& header : _headers) {
				header.msg_hdr.msg_namelen = sizeof(sockaddr_in);
			}
			auto const count = ::recvmmsg(peer.descriptor, _headers.data(), BatchSize, MSG_DONTWAIT, nullptr);
			if (count <= 0) {
				break;
			}
			if (peer.started) {
				auto const now = _cluster.now();
				for (std::size_t i = 0; i < static_cast<std::size_t>(count); ++i) {
					handle(peer, now, fromSocketAddress(_sources[i]), wrapMemory(_data[i].data(), _headers[i].msg_len));
				}
			}
			if (static_cast<std::size_t>(count) < BatchSize) {
				break;
			}
		}
		if (peer.started) {
			askForDeadline(index, _cluster.now());
		}
	}

	void handle(PeerSlot& peer, TimestampMs now, Address const& source, MemoryView datagram) {
		++_sums.received;
		_sums.receivedBytes += datagram.size();

		auto const opened = _seal.open(datagram, wallTimeUs());
		if (!opened) {
			++_sums.invalid;
			return;
		}
		auto const begin  = Clock::now();
		auto const output = peer.engine.onMessage(now, source, *opened);
		_sums.engineNanoseconds += nanosecondsSince(begin);
		if (output) {
			execute(peer, now, *output, false);
		}
	}

	void tick(TimestampMs now) {
		if (!_killed && now >= _cluster.killAtMs()) {
			_killed = true;
			killMortals();
		}

		for (std::size_t i = 0; i < _peers.size(); ++i) {
			auto& peer = _peers[i];
			if (!peer.started) {
				if (peer.descriptor < 0 || now < peer.startAtMs) {
					continue;
				}
				peer.started = true;
				_due[i]      = now;
				for (auto const& address : _cluster.bootstraps) {
					static_cast<void>(peer.engine.addBootstrap(address, now));
				}
			}
			if (_due[i] > now) {
				continue;
			}
			_sums.worstDelayMs = std::max(_sums.worstDelayMs, now - _due[i]);
			++_sums.ticks;
			auto const output = peer.engine.onTick(now);
			if (output) {
				execute(peer, now, *output, true);
			}
			askForDeadline(i, now);
		}
	}

	/// The time can have passed already, such as that of a seed which was not needed until now.
	void askForDeadline(std::size_t index, TimestampMs now) noexcept {
		auto const deadline = _peers[index].engine.nextDeadlineMs();
		_due[index]         = deadline ? std::max(*deadline, now) : Never;
	}

	/// As if their processes were killed: the others only get "port unreachable".
	void killMortals() noexcept {
		for (std::size_t i = 0; i < _peers.size(); ++i) {
			auto& peer = _peers[i];
			if (_cluster.isMortal(peer.id)) {
				::close(peer.descriptor);
				peer.descriptor = -1;
				peer.started    = false;
				_due[i]         = Never;
			}
		}
	}

	static uint64 wallTimeUs() noexcept {
		auto const now = std::chrono::system_clock::now().time_since_epoch();

		return static_cast<uint64>(std::chrono::duration_cast<std::chrono::microseconds>(now).count());
	}

	static uint64 keyOf(uint32 holder, uint32 dead) noexcept { return (static_cast<uint64>(holder) << 32U) | dead; }

	void execute(PeerSlot const& peer, TimestampMs now, StepOutput const& output, bool isTick) {
		for (auto const& event : output.events) {
			if (auto const* suspected = std::get_if<PeerSuspected>(&event)) {
				auto const id = numberOf(suspected->node.id);
				if (!_cluster.isDead(id, now)) {
					++_sums.suspected;
					continue;
				}
				auto& finding = _findings.try_emplace(keyOf(peer.id, id), Finding{.holder = peer.id, .dead = id}).first->second;
				if (!finding.suspectedMs) {
					finding.suspectedMs = now - _cluster.killAtMs();
					finding.wasTold     = !isTick;
				}
				finding.confirmations = suspected->confirmations;
			} else if (auto const* dead = std::get_if<PeerDead>(&event)) {
				if (_cluster.isDead(numberOf(dead->node.id), now)) {
					++_sums.deathsFound;
					auto const id      = numberOf(dead->node.id);
					auto&      finding = _findings.try_emplace(keyOf(peer.id, id), Finding{.holder = peer.id, .dead = id})
												 .first->second;
					finding.foundMs = now - _cluster.killAtMs();
					finding.isRumor = !isTick;
				} else {
					++_sums.falseDeaths;
					_sums.falseHubDeaths += (numberOf(dead->node.id) < FirstMortalId) ? 1U : 0U;
				}
			} else if (std::holds_alternative<SelfRefuted>(event)) {
				++_sums.refuted;
			}
		}
		for (auto const& directive : output.directives) {
			send(peer, std::get<SendDatagram>(directive));
		}
	}

	void send(PeerSlot const& peer, SendDatagram const& datagram) {
		std::array<byte, MaxDatagramSize> buffer;
		auto const sealed = _seal.close(datagram.message, wallTimeUs(), wrapMemory(buffer.data(), buffer.size()));
		if (!sealed) {
			++_sums.notSent;
			return;
		}

		auto const& message = datagram.message;
		if (std::holds_alternative<ConnectRequest>(message) || std::holds_alternative<ConnectResponseAck>(message)
			|| std::holds_alternative<ConnectResponseRedirect>(message)
			|| std::holds_alternative<ConnectResponseRejected>(message)
			|| std::holds_alternative<DisconnectMessage>(message)) {
			++_sums.joinMessages;
		}

		auto const destination = toSocketAddress(datagram.destination);
		auto const size        = static_cast<std::size_t>((*sealed).size());
		auto const sent        = ::sendto(peer.descriptor, buffer.data(), size, MSG_DONTWAIT,
										  reinterpret_cast<sockaddr const*>(&destination), sizeof(destination));
		if (sent < 0) {
			++_sums.notSent;
		} else {
			++_sums.sent;
			_sums.sentBytes += size;
		}
	}

	/// Look at the peers, starting where the last call stopped looking into views.
	void publish(TimestampMs now) {
		State state{.wrongTime = _seal.counters().wrongTime};
		for (auto const& peer : _peers) {
			if (!peer.started) {
				continue;
			}
			auto const size = static_cast<uint64>(peer.engine.model().members().size());
			++state.up;
			auto const counters = peer.engine.stats().counters;
			state.fromFuture += counters.fromFuture;
			state.misdirected += counters.misdirected;
			state.notAsked += counters.notAsked;
			state.joined += (size > 0) ? 1U : 0U;
			state.links += size;
			state.smallestView = std::min(state.smallestView, size);
			state.largestView  = std::max(state.largestView, size);
			state.entryDrops += (peer.id < FirstMortalId) ? readDrops(peer.descriptor) : 0U;
			state.leastHealthy = std::max<uint64>(state.leastHealthy, peer.engine.localHealthMultiplier());
		}
		for (std::size_t looked = 0; looked < _peers.size() && state.linksChecked < MaxLinksChecked; ++looked) {
			_nextChecked = (_nextChecked + 1U) % _peers.size();
			if (!_peers[_nextChecked].started) {
				continue;
			}
			for (auto const& member : _peers[_nextChecked].engine.model().members()) {
				++state.linksChecked;
				state.hubLinks += (numberOf(member.id) < FirstMortalId) ? 1U : 0U;
				if (_cluster.isDead(numberOf(member.id), now)) {
					++state.deadLinks;
				} else if (TribeModel::isSuspected(member.peer)) {
					++state.suspects;
				}
			}
		}

		std::lock_guard const lock{_mutex};
		_published.add(_sums);
		_sums  = {};
		_state = state;
	}

	static uint64 nanosecondsSince(Clock::time_point begin) noexcept {
		return static_cast<uint64>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - begin).count());
	}

	Cluster const&           _cluster;
	Seal                     _seal;
	std::vector<PeerSlot>    _peers;
	std::vector<TimestampMs> _due;
	int                      _epoll;
	bool                     _killed{false};
	std::size_t              _nextChecked{0};
	Sums                     _sums{};
	std::unordered_map<uint64, Finding> _findings{};  ///< By holder and dead peer.

	std::mutex _mutex{};
	Sums       _published{};
	State      _state{};

	std::array<std::array<byte, MaxDatagramSize>, BatchSize> _data{};
	std::array<sockaddr_in, BatchSize>                       _sources{};
	std::array<iovec, BatchSize>                             _vectors{};
	std::array<mmsghdr, BatchSize>                           _headers{};
};


/// Bind the next free port. Ports of other programs are left alone, as SO_REUSEADDR is not set.
int
openSocket(Address& address, Options const& options) {
	auto const descriptor = ::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (descriptor < 0) {
		throw std::system_error{errno, std::generic_category(), "socket"};
	}
	if (options.receiveBuffer > 0) {
		auto const size = static_cast<int>(options.receiveBuffer);
		::setsockopt(descriptor, SOL_SOCKET, SO_RCVBUF, &size, sizeof(size));
	}
	if (!options.device.empty() && ::setsockopt(descriptor, SOL_SOCKET, SO_BINDTODEVICE, options.device.data(),
												static_cast<socklen_t>(options.device.size())) != 0) {
		throw std::system_error{errno, std::generic_category(), "SO_BINDTODEVICE"};
	}
	for (; address.port < std::numeric_limits<uint16>::max(); ++address.port) {
		auto const target = toSocketAddress(address);
		if (::bind(descriptor, reinterpret_cast<sockaddr const*>(&target), sizeof(target)) == 0) {
			return descriptor;
		}
		if (errno != EADDRINUSE) {
			break;
		}
	}
	throw std::system_error{errno, std::generic_category(), "bind"};
}


std::vector<std::vector<PeerSlot>>
makePeers(Options const& options, MemoryManager& memory, Address address) {
	std::vector<std::vector<PeerSlot>> result(options.threads);
	auto const generation = static_cast<uint64>(options.startAt) * 1000U;
	for (uint32 i = 0; i < options.peers; ++i) {
		auto const id     = options.firstId + i;
		auto const random = mix((static_cast<uint64>(id) << 32U) ^ generation);
		PeerSlot   peer{};
		peer.id         = id;
		peer.descriptor = openSocket(address, options);
		// Entry points and large views are there from the beginning.
		peer.startAtMs  = (id < FirstMortalId || options.joinSeconds == 0) ? 0U : random % (options.joinSeconds * 1000U);
		auto engine     = makeTribeEngine(memory, NodeInfo{.id = {.low = id}, .gen = generation}, address,
										  options.membership, mix(random));
		if (!engine) {
			throw std::runtime_error{"not enough memory for the engines"};
		}
		peer.engine = engine.moveResult();
		peer.engine.setClock(0, generation);  // Cluster::now() counts from there, with the clock of the system.
		result[i % options.threads].push_back(mv(peer));
		++address.port;
	}
	std::printf("peers=%u first-id=%u last-port=%u view=%u/%u\n", options.peers, options.firstId, address.port - 1U,
				options.membership.targetPeers, options.membership.maxPeers);

	return result;
}


/// This computer has other work to do as well: never take what that needs.
char const*
findShortage(Options const& options) {
	auto const tracked = readNumber("/proc/sys/net/netfilter/nf_conntrack_count");
	if (tracked && *tracked > options.maxTracked) {
		return "the kernel tracks too many connections";
	}
	if (readKiB("/proc/meminfo", "MemAvailable:") / 1024U < options.minFreeMiB) {
		return "not enough free memory";
	}

	return nullptr;
}


float64
processorSeconds() noexcept {
	rusage usage{};
	::getrusage(RUSAGE_SELF, &usage);
	auto const seconds = [](timeval const& time) {
		return static_cast<float64>(time.tv_sec) + (static_cast<float64>(time.tv_usec) * 1e-6);
	};

	return seconds(usage.ru_utime) + seconds(usage.ru_stime);
}


void
printReport(TimestampMs now, float64 seconds, float64 cores, uint64 drops, Sums const& sums, State const& state) {
	auto const each = [](uint64 sum, uint64 count) {
		return (count > 0) ? static_cast<float64>(sum) / static_cast<float64>(count) : 0.0;
	};
	std::printf("t=%.0f up=%lu joined=%lu view=%.1f view-min=%lu view-max=%lu dead-links%%=%.2f suspects%%=%.3f "
				"hub-links%%=%.1f rx/s=%.0f tx/s=%.0f join/s=%.0f MB/s=%.2f unsent=%lu drops=%lu entry-drops=%lu invalid=%lu "
				"wrong-time=%lu from-future=%lu misdirected=%lu not-asked=%lu "
				"suspected=%lu refuted=%lu "
				"found=%lu false=%lu false-hubs=%lu engine-us=%.2f late-ms=%lu lhm=%lu cores=%.2f rss-mb=%lu tracked=%lu\n",
				static_cast<float64>(now) / 1000.0, state.up, state.joined, each(state.links, state.up),
				(state.up > 0) ? state.smallestView : 0U, state.largestView,
				100.0 * each(state.deadLinks, state.linksChecked), 100.0 * each(state.suspects, state.linksChecked),
				100.0 * each(state.hubLinks, state.linksChecked),
				static_cast<float64>(sums.received) / seconds, static_cast<float64>(sums.sent) / seconds,
				static_cast<float64>(sums.joinMessages) / seconds,
				static_cast<float64>(sums.receivedBytes + sums.sentBytes) / seconds / 1e6, sums.notSent, drops,
				state.entryDrops, sums.invalid, state.wrongTime, state.fromFuture, state.misdirected, state.notAsked,
				sums.suspected, sums.refuted, sums.deathsFound, sums.falseDeaths,
				sums.falseHubDeaths, each(sums.engineNanoseconds, sums.received) / 1000.0, sums.worstDelayMs,
				state.leastHealthy, cores,
				readKiB("/proc/self/status", "VmRSS:") / 1024U,
				readNumber("/proc/sys/net/netfilter/nf_conntrack_count").orElse(0U));
	std::fflush(stdout);
}


void
printDeaths(std::vector<std::unique_ptr<Worker>> const& workers, bool isListed) {
	std::vector<TimestampMs> times;
	for (auto const& worker : workers) {
		for (auto const& finding : worker->findings()) {
			if (finding.foundMs) {
				times.push_back(*finding.foundMs);
			}
			if (isListed) {
				auto const orNever = [](Optional<TimestampMs> const& time) {
					return time ? static_cast<int64>(*time) : -1;
				};
				std::printf("death holder=%u dead=%u suspected=%ld found=%ld confirmations=%u told=%d rumor=%d\n",
							finding.holder, finding.dead, orNever(finding.suspectedMs), orNever(finding.foundMs),
							finding.confirmations, finding.wasTold ? 1 : 0, finding.isRumor ? 1 : 0);
			}
		}
	}
	if (times.empty()) {
		return;
	}
	std::sort(times.begin(), times.end());
	auto const at = [&times](float64 share) {
		return static_cast<float64>(times[static_cast<std::size_t>(share * static_cast<float64>(times.size() - 1U))])
				/ 1000.0;
	};
	std::printf("deaths-reported=%zu p50=%.1f p90=%.1f p99=%.1f last=%.1f\n", times.size(), at(0.5), at(0.9), at(0.99),
				at(1.0));
}


int
run(Options const& options) {
	auto const address = tryParseAddress(options.bind);
	if (!address || !(*address).isIPv4()) {
		throw std::invalid_argument{"--bind needs an IPv4 address and a port"};
	}

	Cluster cluster{
			.options    = options,
			.bootstraps = parseAddresses(options.bootstraps),
			.seal       = Seal{options.membership.clusterId},
	};
	if (!options.clusterSecret.empty() && !cluster.seal.addKey(1, options.clusterSecret.view())) {
		throw std::invalid_argument{"--cluster-secret can not be used"};
	}
	cluster.start = (options.startAt > 0)
			? std::chrono::system_clock::time_point{std::chrono::seconds{options.startAt}}
			: std::chrono::system_clock::now();

	MemoryManager memory{engineMemory(options)};
	std::vector<std::unique_ptr<Worker>> workers;
	for (auto& peers : makePeers(options, memory, *address)) {
		workers.push_back(std::make_unique<Worker>(cluster, mv(peers)));
	}
	std::fflush(stdout);
	std::this_thread::sleep_until(cluster.start);

	std::vector<std::thread> threads;
	for (auto& worker : workers) {
		threads.emplace_back([&worker]() { worker->run(); });
	}

	char const* shortage    = nullptr;
	auto        before      = Clock::now();
	auto        coresBefore = processorSeconds();
	auto        dropsBefore = readKernelDrops();
	TimestampMs nextMs      = TimestampMs{options.reportEvery} * 1000U;
	while (!stopAsked) {
		std::this_thread::sleep_for(std::chrono::milliseconds{200});
		shortage       = findShortage(options);
		auto const now = cluster.now();
		if (shortage || now >= TimestampMs{options.seconds} * 1000U) {
			stopAsked = true;
		}
		if (now < nextMs && !stopAsked) {
			continue;
		}
		nextMs += TimestampMs{options.reportEvery} * 1000U;

		Sums  sums{};
		State state{};
		for (auto& worker : workers) {
			worker->collect(sums, state);
		}
		auto const time    = Clock::now();
		auto const cores   = processorSeconds();
		auto const drops   = readKernelDrops();
		auto const seconds = std::max(0.001, std::chrono::duration<float64>(time - before).count());
		printReport(now, seconds, (cores - coresBefore) / seconds, drops - dropsBefore, sums, state);
		before      = time;
		coresBefore = cores;
		dropsBefore = drops;
	}

	for (auto& thread : threads) {
		thread.join();
	}
	printDeaths(workers, options.listDeaths);
	if (shortage) {
		std::printf("Stopped early: %s\n", shortage);
	}

	return shortage ? EXIT_FAILURE : EXIT_SUCCESS;
}


char const*
findProblem(Options const& options) noexcept {
	if (options.threads == 0 || options.threads > options.peers) {
		return "--threads must be 1 to --peers";
	}
	if (options.reportEvery == 0) {
		return "--every must not be 0";
	}
	if (options.kill < 0 || options.kill >= 1) {
		return "--kill must be at least 0 and below 1";
	}

	return nullptr;
}

}  // anonymous namespace


int
main(int argc, char const* argv[]) {
	using clime::Parser;

	Options options{};
	auto&   membership = options.membership;

	auto const action = Parser{"Run many peers, each with its own socket. Start one on each computer of a test"}
			.options({
					Parser::printHelp(),
					Parser::printVersion("tribe_swarm", AppVersion),
					{{"b", "bind"}, "Address of the first peer, others get the next ports", &options.bind},
					{{"d", "device"}, "Send through this interface, whatever the routes say", &options.device},
					{{"B", "bootstraps"}, "Entry points of the cluster, separated by commas", &options.bootstraps},
					{{"K", "cluster-secret"}, "Sign all datagrams with this secret", &options.clusterSecret},
					{{"I", "first-id"}, "Id of the first peer. Those below 1000 start at once and never die",
					 &options.firstId},
					{{"n", "peers"}, "Peers in this process (default: 100)", &options.peers},
					{{"T", "threads"}, "Threads (default: 1)", &options.threads},
					{{"R", "receive-buffer"}, "Bytes for each socket (default: 0, that of the system)",
					 &options.receiveBuffer},
					{{"A", "start-at"}, "Unix time at which all computers start (default: now)", &options.startAt},
					{{"j", "join-seconds"}, "Peers start within this time (default: 10)", &options.joinSeconds},
					{{"t", "seconds"}, "Time to run (default: 60)", &options.seconds},
					{{"e", "every"}, "Seconds between reports (default: 5)", &options.reportEvery},
					{{"k", "kill"}, "Share of the peers that die at once, the same for all computers", &options.kill},
					{{"D", "kill-at"}, "When they die, in seconds (default: 30)", &options.killAt},
					{{"c", "max-tracked"}, "Stop when the kernel tracks more connections (default: 200000)",
					 &options.maxTracked},
					{{"m", "min-free-mib"}, "Stop when less memory is free (default: 2048)", &options.minFreeMiB},
					{{"l", "list-deaths"}, "Tell how each peer found each death", &options.listDeaths},
					{{"x", "max-peers"}, "Largest view of a peer (default: 16)", &membership.maxPeers},
					{{"y", "target-peers"}, "Peers that a peer looks for (default: 12)", &membership.targetPeers},
					{{"s", "max-seeds"}, "Seeds a peer keeps (default: 32)", &membership.maxSeeds},
					{{"g", "max-gossip"}, "Rumors that wait at a peer (default: 32)", &membership.maxGossipEntries},
					{{"z", "max-tombstones"}, "Tombstones a peer keeps (default: 32)", &membership.maxTombstones},
					{{"i", "probe-interval-ms"}, "Time between probes (default: 1000)", &membership.probeIntervalMs},
					{{"a", "ack-timeout-ms"}, "Time to answer a probe (default: 500)", &membership.ackTimeoutMs},
			})
			.parseDetailed(argc, argv);
	if (!action) {
		auto const& error = action.getError();
		if (!error.cause) {
			return EXIT_SUCCESS;
		}
		std::cerr << "Invalid argument at index " << error.index << ": " << error.cause << '\n';

		return EXIT_FAILURE;
	}
	if (auto const* problem = findProblem(options)) {
		std::cerr << problem << '\n';

		return EXIT_FAILURE;
	}

	auto const onSignal = [](int) { stopAsked = true; };
	std::signal(SIGINT, onSignal);
	std::signal(SIGTERM, onSignal);

	try {
		auto const entryPoints   = static_cast<uint32>(parseAddresses(options.bootstraps).size());
		membership.maxBootstraps = std::max(membership.maxBootstraps, entryPoints);

		return run(options);
	} catch (std::exception const& ex) {
		std::cerr << "Failed: " << ex.what() << '\n';

		return EXIT_FAILURE;
	}
}
