# RFC: Weakly consistent Group membership and discovery protocol

This document defines a protocol used by applications that wish to form a communication group,
discover existing group membership and failure of other group members.
The protocol is an implementation of previously described SWIM protocol with minor changes.


# Motivation
In distributed systems participants may not be pre-determined. That is to say that it is not possible to have a static
list of all the nodes forming a communication group - cluster. This property is critical, as individual nodes may be
taken out for service or replaced. This also enables scalability of the cluster as new nodes can be added as required.
Given that nodes can join and leave the group in any order and at any time (unpredictably), it is thus required for any
node to keep track of peers that the node can communicate with.

On the other hand it may not be practical to keep track of all the members for extremely large clusters. If nodes join
and leave group at a steady rate and each such event requires message exchange - number of such messages will grow with
the size of a cluster limiting available bandwidth resources that are required for usuful work of the cluster.
Huge cluster are not the only kind of systems that has such need. It may also be beneficial to use membership
protocol on a resource constrained systems aka IoT devices.

That is why this implementation of SWIM includes a notion of peer capacity - that is maximum number of peers one given
node can have / track. Note that this setting not required for to be the same for each peer. This trade-off makes this
implementation a weakly consistent/ probability based one, as it it possible for a given node to be tracked only by one
other peer to be consider a part of the group.

Key observation here is that for a node to be part of a group it must be in a list of peers of at list one other node.
It is not enough for a node to know other peers. This peers must know about that node as 'connections' are symmetrical.


# Messages
The propoed protocol is based on idea of gossip and is designed to be used over datagram oriented communications.
No provision is made for a message to carry any field for the size of the whole message. This serves to minimise the
total size of the datagram. In case if protocol is used over communication protocol that does not readely provide
message size (such as TCP stream, or serial communication), a protocol message should be wrapped into additional data
frame. Such modification are out of scope of this document.

All messages start with a one byte-code of the message type. If byte-code can not be recognised - that is first byte
of the received datagram is not a valid message code - the whole datagram must be considered ill formed and dropped.
Given that protocol supports direct and indirect messages - that is a message from nodeA to nodeB can be relayed by nodeC
as in the case of an indirect ping - most messages carry target node ID and source node ID.

    Broadcast[1]    src[NodeInfo]
    Leave[1]        src[NodeInfo]   target[NodeInfo]    token[]
    JoinReq[1]      src[NodeInfo]   target[NodeInfo]    token[]     auth[]
    JoinNak[1]      src[NodeInfo]   target[NodeInfo]    token[]     domain[8] code[8] etag[s]
    JoinRedirect[1] src[NodeInfo]   target[NodeInfo]    token[]     domain[8] code[8] etag[s] alt[NodeInfo] address[]
    JoinAck[1]      src[NodeInfo]   target[NodeInfo]    token[]     desc: NodeInfo
    PingRequest[1]  src[NodeInfo]   target[NodeInfo]    token[]     ttl[1] gossip[]
    PingRespose[1]  src[NodeInfo]   target[NodeInfo]    token[]     ttl[1] gossip[]

All messages carry a field `src` of type `NodeInfo` used to identify message sender.


### Node identify
Node identify is represented by a 32bit number. This can be a persistent identified or node may chose not to have a
persistent identity.
Each time a node loses communication with the group - as in a case of network particion or temporary network drop -
a node may be 'sustepected' by other peers in the group. Peer sustpecting a node of being down - decciminate this
suspecions using gossip. If suspected node receives such gossip - it must refute this rumor by increasing its own
`generation` number and anouncing its new generation number to th group via gossip mechanism.


In addition, each node maintains a counter for number of times its local model has been updated. This counter is
included with each message so receiving node has an opportunity to select only changes since the last update.

`NodeInfo` is a 16 byte struct in the form of:

    nodeId[4]
    gen[4]
    comm_seq[8]

Communicating this information each recepient of a message has opportunity to identify change of generation of a node and
record it's comm sequence. When this comm_seq is communicated back to the node - it is used to figure out last
'confirmed' message id.

All messages directed at another node also has `target` nodeInfo field. Its main purpose is to allow recepients to
filter out messages from unknown sources. Alternatively this field may be used for peer-to-peer routing. It may alos be
used by recepient to check what generation on the node sender is aware of. In case if a node is suspected to be
unavailable and need to refute suspecion - it needs to increment generation and make sure its generation is greater then
the one in the `target` field of the gossip message. There is no action required if the target message feauteres older
gerenation.
`comm_seq` field serves to communicate to target what is the lates message received by the source.


### Token
All direct communitaions messages include `token` field. this is an equivalent of `cookies` in HTTP messages and is
expected to be returned in response as is.
Basic use case is to distinguish connection attempts that a single node may issues and avoid spurious 'ack' messages
from seed imposters when no connection request has been actually issued.

`Poing` message is expected to return 'toke' passed in the `ping` message to make sure there is no spoofed 'pong` or
unsolicited responses.

`Leave` message is using `token` field in a different way as, this message expects no reply. `Token` here is
the token sent by the source during `connection` request phase. This imlies that a node can only resounably send `leave`
message to peers is previously has connected to.


## Message details
Message are divided into communication categories with regards to the state of the session. This are
 * Joining a new group
 * Leaving a existing group
 * Ongoing communication/gossip
 * Broadcast


### Joining a group
  Joining a group is done by a node wishing to join, that is not already a member of the group it wishes to join,
by sending a `JoinReq` to another node, known to be a member of the target group. It is up to that group member to decide if to admit a new member into the group
based on local its configuration. It is assumed for the purpose of this sections that a new node already has some details about the group,
such as an initial list of group members it can contact to request admission. Such nodes referred to as `seed`.

    JoinReq[1]      src[NodeInfo]   target[NodeInfo]    token[]     auth[]

  A request sent from a non-group member to the group member node in order to join recipient's group.
With this request a sender introduces itself to a recipient and request to join it's group. The recipient will handle
such request in ocordence with it's local configuration. Handling options include:
 - Ignore the request. It is desirable in some situations to configure a node not to respond to join request even if
 a node could have otherwise accepted such request. For example - if node must be taken our for maintenance or
 it is in the process of leaving the group - it should not accept new requests.
 - Reject request (see `JoinNak`).
 - Reject with redirection (see `JoinRedirect`).
 - Accept the request to join. (see `JoinAck`).

    JoinNak[1]      src[NodeInfo]   target[NodeInfo]    token[]     domain[8] code[8] etag[s]

  This message informs the request sender that it's request to join has been rejected and provides a reason for rejection.
It is up to the requester to decide what to do next.
Fields `domain` `code` and `etag` string form a common error reporting structure used by the protocol to report errors where the can be transmitted.
Note that a request can be rejected if an authentication is required and the request was sent with no authentication credentials.
In this case a code can indicate the actual reason and etag can represent a hint for a connection token.

    JoinRedirect[1] address[] domain[8] code[8] etag[s]

Similarly to `JoinNak`, but provides an alternative address requester can try to dial in order to join the group.
Note that this response imply that the request would have been accepted by the recipient if not for some run-time condition such as being at capacity.


    JoinAck[1] desc[NodeInfo]

  A connection request has been accepted and recipient acknowledged that a sender is now part of its group.
This message can be think of as a 'welcome to the group' message containing useful group details (maybe sampled)


### Leaving a group
It is a responsibility of each node to estimate group membership. Thus when node decides to leave the group - no message
is technically required. However the detection takes time and results in number of gossip rounds for information to be
propagated through a cluster. In order to simplify the process and save some bandwidth - a node may chose to send a "leave"
message, informing other group members that it is voluntarily leaving the group.

    Leave[1] src[NodeInfo]

Informs the group that node has left the group voluntarily.

### Ongoing gossip
After a node has successfully joined a group it can participate in a group gossip - a way to distribute information among peers.
All of the gossip is piggy-back on two main messages - ping request and ping response.

    PingRequest[1] srcId[NodeID] targetId[NodeID] ttl[1] payload[]

This message communicates that requester wished to check the status / health of a request target and, in case target is
present to share some information, e.g. gossip.
`src` - is the Id of the requester for target node to reply to. Note since message can be relayed to the target by other nodes
source IP address from which the message been received is not guaranteed to be the IP of the requester (src node id)
`target` - Id of the target node to check the status of.
`ttl` - in uint8 indicating if message is to be relayed. If it is 0 - the message is direct from source to the target. Otherwise
if the recipient of the message is not its target - it is allowed to forward the message to the target (if the target is in the routing table of the recipient)
subtracting 1 from ttl. Note message should not be forwarded if ttl==1 and recipient does not know target's address.
`payload` - is a gossip info that the source request wishes to share with the target. This info typically includes announcements
of the dead peers, peers that left the group, newly joined peers etc. It can also include crypto key-chain updates as
defined by extensions.

    PingRespose[1] srcId[NodeID] targetId[NodeID] ttl[1] payload[]

If the recipient of the message is the target of the ping request - it can reply with the `PingRespose` message back to
the targetId (which is not guaranteed to be the IP address where the message been received from).

`srcId` - is the id of the node that requested the ping.
`targetId` - is the Id of the ping target. That is the node replying with `PingRespose` message.
`ttl` - value from `PingRequest`. Note ping target is required to reply to the requester directly so ttl can not be
used here to route the message, however it may be useful for requester to estimate number of hops the request took.
`payload` - the data that target wishes to share with the requester.


### Broadcast
In addition to direct peer-to-peer communication, protocol has provisions for UDP broadcasting capabilities to facilitate peer discovery.
Note that broadcast may not be supported by network environment (disable on switches) and should not be relayed upon as a sole means of peer discovery.
Furthermore - broadcast may not be enabled on a peer level due to security considerations.
Thus broadcast message is only designed to announce presence of a node that can be used as a seed.

    Broadcast[1] self[NodeInfo]

Broadcasting this message announces presence of a node described in the `self` field of the message.
recipients of this message interested in Communication with the source of this message will contact the node directly.


## Communication session example:
In this example a node 'new node {321}'@10.3.2.1:2823 is joining a peer group via seed node 'seed peer {37}' @ 10.3.2.17:1717.
```
New Node -> Seed Peer:
    JoinReq {id: 321, gen: 0, com_seq: 2} {id: 37, gen: 2, com_seq: 0} token[0] auth[0] addr: "tcp:10.3.2.1:2823"
New Node <- Seed Peer:
    JoinNak {id: 37, gen: 2, com_seq: 881} {id: 321, gen: 0, com_seq: 2} 7115 "Auth-expected" "0x1232173fdsaf"
New Node -> Seed Peer:
    JoinReq {id: 321, gen: 0, com_seq: 2} {id: 37, gen: 2, com_seq: 0} token[0] auth:"{some auth}" addr: "tcp:10.3.2.1:2823"
New Node <- Seed Peer:
    JoinAck {id: 37, gen: 2, com_seq: 881} {id: 321, gen: 0, com_seq: 2}
....

New Node -> Peer: PingRequest src:{id: 321, gen: 0} target: {id: 221, gen: 3} seq: 6253 ttl:0 { deadPeers: [84], }
New Node <- Peer: PingRespose src:{id: 321, gen: 0} target: {id: 221, gen: 3} seq: 6253 ttl:0 { capacity: 3, peers: 2, sample: {
members: [{id: 321, gen: 0}, {id: 763, gen: 7}]
}
}

New Node -> Seed Peer: Leave[1] src[NodeInfo]

```


### Little things
Protocol behaviour under boundary condition.

Protocol is design to be used with minimal set of guarantes from the network. Most importantly, in-order delivery is
not expected, but message integrety is required. For example, a node connecting to another node can be expected to send
multiple connection request messages.
To help with handling of replayed messages - a each message contains nodeId and comm_seq - Id of the node sending the message and
always incrementing number, roughly representing number of messages sent. Each recepient of a message records latest comm_seq number from a node
and only accpets messages with number heigher then already recorded for that node.

Implementation must also take into account security considerations such as unsolicited messages. For example -
a node might receive Connection Ack message when it did not send a connection request. It would be a mistake to accept
such connection confirmation and add node to the list of connected peers.


All messages sent by a node contain nodeId and its generation. All messages where recepient Id and nodeId are the same - are ignored.
(No messages from self to self).

Model of a tribe is a node-local representation of the peers network and its state. This represenation is not
complete, but eventually consistent. Or at least sufficient for local decision by a node.

Model consistes of 3 groups of node:
- Bootstrap nodes - a list of network addresses to attemp to connect to in order to get network info.
- Seed - network nodes (address and (nodeId, generation)) - discovered during node lifetime.
- Members/peers - a list of network nodes (address and (nodeId, generation)) that this (owner of a model) node - has explicitly connected to.

Invariant of this model:
    - same network address can be in only one list.
    - Same nodeId can only be in one list.
    - number of seed is less then or equal to configurable max number of seeds.
    - number of peers is less then or equal to configurable max number of peers.

The model of the network is updated by each valid message received. As a result of a model update a
number of new messages can be issued by a node. In that sence the model is similar to actor model where a model
is a updated through exchange of messages and in resource to a message a number (usually 0 or 1) messages are produced.
Each processed message changes model and how next message is going to be processed.

#### Broadcast
When a broadcast message received from a new node - remote address of the messsage is added to seeds along with
nodeId in that message.

If source address of the broadcasted message is *in* the bootstrap list of addresses (not in seeds and not in peers):
    => Bootstrap address promoted to seed node, given we have nodeId and address.
Else If broadcasted nodeID is *in* a list of seeds (not in bootstrap and not in peers):
    - If broadcasted generation is < seed's - ignore.
    - Else:
        - If broadcast source address is the same as the seed's one => ignore
        - Else => update seed address (?)
Else If broadcasted nodeId is *in* the list of peers:
    - If broadcasted generation is < peer's - ignore.
    - Else:
        - If the address is the same => record generation update, and ignore.
        - Else:
            - If peer 'alive' - ignore address change (???)
            - Else: => peer 'sustepected' to change address.
Else (broadcasted nodeId is not known):
    - If recepient is (isPromiscuous: `true`) and number(seeds) < maxSeeds:
        => Add nodeId and source address to the list of seeds.
    - Else => ignore


### Connection Request (recv)
Nodes connect to other nodes to form a network of tracked peers by sending 'connection request' to the peer a node
wants to connect to. Explicit connection process allows to establish initial network reachability of the target node.
When a node receive connection request it *should* check that id of the node is indeed it's id.
Node receiving a request may be at capacity - meaning it has no space in peers table to add new entry. 
In this case a new peer requesting connection my be added to the list of seed to be connected to if one of the members dies
or disconnects - forming a queue. Note that that queue may be full as well - in which case connection request is dropped.
Node also has a configurable option to redirect connecting node to an alternative peer. In this case peer with highest chance to be alive and the least estimated number of
traked peers is chosen.

It is possible that a connection request is received from a bootstrap node or seed node. In which case if connection
is successful - a node is 'promoted' to member status.
It is also possible that a connection request is received from an existing member that may/may not been marked as 'sustepected'.
In this case a generation is compared. It is possible that a request is a retrasmitted/out of order message. It is
also possible that an nodeId restarted and attempts to re-join that network not knowing its latest generation number.


If connection request received and (allowedAcceptConnection: true):
    - If (hasCapacity: true):
        => Validate connection credentials and if valid - accept connection by responding with own ID, token passed,
        and known peer table.
    - Else:
        - If (allowedToRedirect: true):
            - Found a peer to redirect to
                => respond with redirect response
            - Else:
                => respond with NAK, add to seeds(?)
        - Else:
            => respond with NAK
Else:
    => respond with NAK (ignore?)


### Connection Ack
When a node wishes to connect with another node - it sends a connection request with a token. When a recepient of such
request accepts a connection - it acknoledges request and returns the same token. This way node requiring a connection can
verify that the node replyes to the right request.

If message.nodeId in seeds AND message.token == seed[nodeId].token:
    => Connection been accepted, promote seed to peers and take its table from the message and add all
    of peers peers to this.seeds. (up to the limit and filtering out known members)
Else:
    => ignore (Note: it is possible to receive unsolicited `ack` messages and
    it is critical from security perspective that such messages are ignored)

### Connection NAck
When a node that received a connection request can not accomodate that request - either accept or redirect to anothere peer -
such node might chose to response with Nack message, communicating that request can not be suttisfied at that time.
No distinction is made if this is a temporary issues or not. Peer network is assumed to be dynamic - so the same connection request may be
suttisfied later when a node configuration or capacity changes.
Note that if a seed rejects connection request - it is marked as 'rejected' in the node seeds table. This is important to
filter out this seed in the future when a successful connection Ack message's table is merged in.

If message.nodeId in seeds AND message.token == seed[nodeId].token:
    => Connection been rejected, demote seed to 'rejected' seed. If new seed is discovered and there is no free space
    to store it in the seeds list - 'rejected' seed will be replaced.
Else:
    => ignore (Note: it is possible to receive unsolicited `nack` messages and
    it is critical from security perspective that such messages are ignored)


### Connection Redirect
Redirect message is treated the same way as Nack message with one notable exception - this NACK message contains alternative address
that the node may chose to consider. If node security settings allows it (isPromiscuous: `true`) - suggested redirect node added to the list of node seeds.

If message.nodeId in seeds AND message.token == seed[nodeId].token:
    => Connection been rejected, demote seed to 'rejected' seed.
        - If (isPromiscuous: `true`):
            => take redirect nodeId and address and add it to the list of seeds. (or replace message.nodeId with it if number(seeds) >= maxSeeds)
Else:
    => ignore (Note: it is possible to receive unsolicited `nack` messages and
    it is critical from security perspective that such messages are ignored)


### Leave
When a node leaves the network - it has an option to send a courteous 'good-buy' message, letting peers know that
the node is no longer available. Alternatively a node can leave network without notifeing peers in which case failure detection mechanism
will detect the fact that node is no longer available and this information will be spread in the network discovering actual state.
"Good manners" of termination in this case has advantage to concer network trafic and keep failure detection bandwith free.
Note that `leave` message is broadcast in nature and not targeted at any one of the node peers.

If message.nodeId in peers:
    => Mark peer as dead. ( A list of dead peers will be propogated with ping/pong messages in the next round)
Else:
    => ignore (No need to gossip about not-existing/unknown peers)


### Ping request
Main mechanism used by the protocol for failure detection is to send 'ping' messages to check if node is still reachable and responsive.
When a node receives 'ping' message from a peer it is expected to reply with 'pong' message in a timely manner to indicate that it is still available.
This opportunity can also be used to communicate extra information about the state of the network, such as peers that left the network and peers that are pronounce dead -
aka 'gossip'.

If message.nodeId in peers:
    => Reply with 'pong' and share latest dead / left gossip.
Else (if allowed to reley ping messages) and message.ttl > 1:
    - If message target is in peers
        => forward message to the target node.
Else:
    => Ignore.


### Pong
When a node receives 'ping' request it is expected to reply with 'pong' message if it is target of the message and is responsive.
This message also an opportunity to spread gossip. Special care must be taken to make sure that duplicated or delayed messages don't disturt the view of the system.

If message.nodeId in peers:
    => Update node probability of being 'alive'.
    => Take gossip about 'dead' and 'left' nodes.
Else:
    => Ignore.


## mDNS
In the realm of dynamic discovery of services on the local area network - a standart exist: multicast mDNS.
It features similar concept requirering newly joining service to anounce its presence via UDP broadcast. The messages
exchange re-use standard DNS message structure whihc enables creation of interoperable implementations.

There is some overlap in the functionality provided by the protocol proposed here and mDNS as far as discovery goes.
Main difference between two approacher is monitoring and membership.
mDNS - relyes on UDP broadcast capability which may be disables on some networks such as cloud infrastructrue and public networks.
Tribe takes this into account and rely on peer-to-peer communication for information distribution.

mDNS has no goal of traking membership. An address is resolved at the time of use. When a client want to consume a service
discovered via mDNS, it relies on cached value which may be expired if service is no longer available. In that aspect - mDNS
adopted very different tradeoff - a view of the system provided to clients may not reflect actual state of the system
and adjustments are made at time of used. In that sense this approach accepts 'false advertising'.
Although it may not be possible to avoid such effects in a distributed system, tribe choses to minimise the time when
non longer available services are reported as present at the cost of extra communicatons. This approach is better suited
for a dynamic environment where services presence changes frequiently.
