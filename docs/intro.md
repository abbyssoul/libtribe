# Introduction

All computations require resources. It may be in the form of memory to store data and intermediate results, or Computational units time - CPU or GPU Cores. Any physical computational system is necessarily limited in access to the resources it requires.
Although it is possible to design a system to have enough capacity for a given task, for many essential applications, resource requirements are not known beforehand. For example, a reactive system where demand is unpredictable doesn't have the option to provision all required resources beforehand. Overprovisioning of resources may not be economically viable.
In other domains, it is simply not acceptable to have a single computation node susceptible to failures - that is being a single point of failure.
Such applications can benefit from `clustering`. That is having a group of computing agents working together on a single task.

Note that by having multiple nodes does **not** eliminate the possibility of any individual node failure. When the multi-node system is viewed as a whole - chances of any single node failing grow with the size of the cluster. So the more nodes there are, more likely it is that at least one will fail. As discussed in [my previous blog about distributed systems](TBD), the main goal of having a system is to make sure that the system continues to function as long as some of the nodes remain functional. In a well design system, the chances of the whole system failure decreasing with the size of the cluster. Chances of simultaneous failure of independent nodes are less than chances of an individual node to fail. That is, if all cluster participants have the same non-zero probability of failure - as the number of participant increases it is almost guaranteed that some nodes will be in a failed state during the life-cycle of a computation. But if the system is designed to handle partial failure -
it may be able to progress. Such systems called resilient. However, building it comes with its own set of challenges.

In a practical distributed system participants can not be pre-determined. That is to say that it is not desirable to have a static list of nodes that form a cluster. This property is critical as individual nodes may be taken out for service or replaced all the while the system as a whole must continue progress. This property also enables scalability of the cluster as new nodes can be added if the task can benefit from new nodes.

For the individual nodes to form a cluster - means nodes must be able to talk to each other to share data (as required by a given task). In order to communicate to other nodes - a given node must know who it can talk to. It must know who its peers are. Given that nodes can join and leave the group unpredictably, it is required for a given node to keep track of their peers. This dynamic nature of a resilient system design excludes the usage of simple static configuration. In the absence of a configuration file that each node must have mean to acquire a list - maybe partial, - of peers. One option to achieve it is to have a dedicated service to keep track of group membership. This solution, although viable - puts a lot of pressure on a single node making it a single point of failure. And this membership registrar must be discovered by peers first and keep track of peers that failed without unregistering. In other words, it must solve the problem of failure detection.
A truly distributed solution is for each individual node to keep track of its peers. Of course, it may not be practical to keep track of *all* the members for huge clusters. If nodes join and leave the group at a steady rate and each such event requires message exchange - a number of messages on the network will grow with the size of a cluster limiting available bandwidth resources needed for computation.
It may also be beneficial to use membership protocol in resource-constrained systems, aka IoT devices.

One classic solution to the failure detection and membership is [SWIM: Scalable Weakly-consistent Infection-style Process Group Membership Protocol](https://research.cs.cornell.edu/projects/Quicksilver/public_pdfs/SWIM.pdf).

 That is why this implementation of SWIM includes a notion of peer capacity - that is the maximum number of peers one given node can have / track. Note that this setting not required to be the same for each peer. This trade-off makes this implementation a weakly consistent/ probability-based as it is possible for a given node to be tracked only by a single another peer to be considered a part of the group.

The key observation here is that for a node to be part of a group, it must be in `list of peers` of at list one other node. It is not enough for a node to know other peers. These peers must know about that node as `connections` are symmetrical.


## Decisions
Designing distributed systems has a lot of challenges. Resilient systems must be able to cope with node failure and continue the computation.
It means there are some choices to be made when designing cluster solutions that depend on the task at hand. An example of such a question - "is it acceptable for two nodes to compute sub-problem?" Maybe the problem at hand is constrained that only a single node can work on a sub-problem. In this case, when the node has failed and the failure has been detected - the task may be re-assigned to a different node.
Alternative design - is when multiple nodes compute the same task and the one who finished first submits results. Other results, if submitted, get rejected or ignored. Such repeated results don't change the overall state of the system.

Yet a different set of questions must be asked about the design of the cluster itself and guarantees it provides. For example:
"Is there ever a definitive view of the cluster at any point in time?". Is there an authority/register that holds a record of all the members of the cluster?
An alternative would be for each member to have a partial view of the group, which makes it impossible to reconstruct full membership at any given point in time.
Also, implementation details question may include:
 - Is it possible for a single node to be part of multiple groups?

It may not be practical to design a universal solution for all cases.
Refer to the [protocol RFC](protocol.md) to see how this project answers these questions.
This may render it not fit for some of the use cases.
