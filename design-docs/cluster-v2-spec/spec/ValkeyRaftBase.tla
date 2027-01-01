---- MODULE ValkeyRaftBase ----
(*
    Protocol level model of Valkey Raft implementation for Cluster v2.

    -   ValkeyRaftBase.tla holds all base data structures and definitions
    -   ValkeyRaft.tla holds the invariants againt which correctness is tested
    -   All other Raft*.tla files hold the actions that operate on the state

    All other modules EXTEND this base and export their actions.

    Core Assumptions:

    -   Nodes are black boxes, receiving messages, commands, timeouts, and can 
        crash or restart. Nodes emit messages and store state the invariants 
        check against
    -   Actions are assumed to be atomic. Internal state managed by the event
        loop is out of scope for this model. Bugs found through the interaction
        of handlers, timers, etc. is out of scope for this model.
    -   Exact timekeeping is out of scope, messages may be delayed arbitrarily
        or dropped, TODO check vs assumptions around TCP use
*)

EXTENDS Naturals, FiniteSets, Sequences, TLC

(*  SERVERS -------------------------------------------------------------------

    X

 *)
\* We use IDs as typed model values for basic type checking
CONSTANTS
    Server,     \* SUBSET of typed model values: node ids, {s_1, s_2, ...}
    Value,      \* SUBSET of ordinary model values
    InitVoters, \* SUBSET Server, initial voters, all others are learners
    InitLeader, \* Server \union {Nil}: leader of term 1
    Nil

ASSUME  /\ InitVoters \subseteq Server 
        /\ InitVoters /= {}
        /\ Nil \notin Server \union Value
        /\ InitLeader \in InitVoters \union {Nil}

\* Some bounds to limit the state space for model checking.
CONSTANTS 
    MaxTerm,    \* Natural
    MaxLogLen   \* Natural
    MaxMessages \* Natural

\* We insert some checks to ensure liveness / invariants aren't trivially satisfied
ASSUME  /\ MaxTerm \in Nat 
        /\ MaxTerm >= 2         \* We need every election to raise the term
        /\ MaxLogLen \in Nat 
        /\ MaxLogLen >= 1       \* TODO
        /\ MaxMessages \in Nat
        /\ MaxMessages >= Cardinality(InitVoters) - 1 \* TODO

\* raftRole (enum)
Leader       == "Leader"        \* Core raft role
Candidate    == "Candidate"     \* Core raft role
Follower     == "Follower"      \* Core raft role
PreCandidate == "PreCandidate"  \* Additional role, extends on core raft role
Learner      == "Learner"       \* Additional role, allows additional backups
Joiner       == "Joiner"        \* Additional role, staged singleton that stepped doen to be added
Roles == {Joiner, Learner, Follower, PreCandidate, Candidate, Leader}

(*  LOG ENTRIES ---------------------------------------------------------------

    Log entries are the records applied to the state machine. Unlike regular 
    k/v stores, applying entries can chnge cluster state. For further detail
    on this behaviour, refer to the section on ConfigTypes.

    To avoid mistyping / mismatching, each entry is assigned to a type and
    has a constructor, which should be called to correctly format the message

 *)
\* raftEntryType (enum)
EntNoop         == "Noop"               \* 
EntData         == "Data"               \* covers SLOT_CHANGE, SET_REPLICA_OF, FAILOVER, NODE_INFO, NODE_FAIL, NODE_RECOVER
EntAddVoter     == "AddVoter"           \* 
EntDelVoter     == "DelVoter"           \* 
EntJoinLearner  == "NodeJoinLearner"    \*
EntJoinVoter    == "NodeJoinVoter"      \*
EntForget       == "NodeForget"         \*
EntryTypes      == {EntNoop, EntData, EntAddVoter, EntDelVoter,
                    EntJoinLearner, EntJoinVoter, EntForget}
ConfigTypes     == {EntAddVoter, EntDelVoter}

EntryArgs == Value \union Server \union {Nil}                   \* Required arguments for entries, shard epochs excluded for now
Proposals == [type : EntryTypes, arg : EntryArgs]           \* Entry before it is in any log, without a term
Entries == [term : Nat, type : EntryTypes, arg : EntryArgs] \* Entry in log, must be built with all fields

MakeProposal(ty, a) == [type |-> ty, arg |-> a]             \* Constructor for proposals
MakeEntry(t, ty, a) == [term |-> t, type |-> ty, arg |-> a] \* Constructor for entry

(*  MESSAGES -----------------------------------------------------------------

    Messages are the only mechanism of communication between nodes. Messages
    need to store a combination of sender/receiver data and content. The
    message content should align to the as-built semantics of the cluster v2
    implementation.

    To avoid mistyping / mismatching, each message is assigned to a type and
    has a constructor, which should be called to correctly format the message

 *)

\* [clusterRaftSendPreVoteRequest, clusterRaftSendRequestVote] VOTE_REQUEST? (TODO: match name)
MsgPreVoteReq   == "PRE_VOTE_REQ"
MsgVoteReq      == "VOTE_REQ"
VoteReqMsgs     == [
    mtype : {MsgPreVoteReq, MsgVoteReq}, 
    msource : Server, 
    mdest : Server,
    mterm : Nat, 
    mlastLogIndex : Nat, 
    mlastLogTerm : Nat
]
MakeVoteReqMsg(ty, i, j, t, lastIdx, lastTerm) == [
    mtype |-> ty, msource |-> i, mdest |-> j, mterm |-> t, 
    mlastLogIndex |-> lastIdx, mlastLogTerm |-> lastTerm
]

\* [clusterRaftSendPreVoteResponse, clusterRaftSendVoteResponse] (TODO: match name)
MsgPreVote      == "PRE_VOTE"
MsgVote         == "VOTE"
VoteRespMsgs    == [
    mtype : {MsgPreVote, MsgVote}, 
    msource : Server, 
    mdest : Server,
    mterm : Nat, 
    mgranted : BOOLEAN

]
MakeVoteRespMsg(ty, i, j, t, granted) == [
    mtype |-> ty, msource |-> i, mdest |-> j, mterm |-> t, mgranted |-> granted
]

\* [clusterRaftSendAppendEntries]. mentries: Seq(Entries), possibly empty
\* (heartbeat); its first entry sits at index mprevLogIndex + 1.

MsgAE   == "AE"
AEMsgs  == [
    mtype : {MsgAE}, 
    msource : Server, 
    mdest : Server, 
    mterm : Nat,
    mprevLogIndex : Nat, 
    mprevLogTerm : Nat, 
    mentries : Seq(Entries),
    mcommitIndex : Nat
]
MakeAEMsg(i, j, t, prevIdx, prevTerm, ents, commit) == [
    mtype |-> MsgAE, msource |-> i, mdest |-> j, mterm |-> t,
    mprevLogIndex |-> prevIdx, mprevLogTerm |-> prevTerm, 
    mentries |-> ents, mcommitIndex |-> commit
]

\* [clusterRaftSendAppendEntriesResponse]. mlastIndex = AckIndex(...): the
\* follower's Len(log) if AckLastIndex, else mprevLogIndex + Len(mentries)
\* (raft.tla's mmatchIndex). Also the reply to INSTALL_SNAPSHOT.
MsgAEAck    == "AE_ACK"
AEAckMsgs   == [
    mtype : {MsgAEAck}, 
    msource : Server, 
    mdest : Server, 
    mterm : Nat,
    msuccess : BOOLEAN, 
    mlastIndex : Nat
]
MakeAEAckMsg(i, j, t, ok, lastIdx) == [
    mtype |-> MsgAEAck, msource |-> i, mdest |-> j, mterm |-> t, 
    msuccess |-> ok, mlastIndex |-> lastIdx
]




\* [clusterRaftMaybeSendTimeoutNow, clusterRaftPrepareShutdown]
MsgTimeoutNow   == "TIMEOUT_NOW"
TimeoutNowMsgs  == [
    mtype : {MsgTimeoutNow}, 
    msource : Server, 
    mdest : Server, 
    mterm : Nat
]
MakeTimeoutNowMsg(i, j, t) == [
    mtype |-> MsgTimeoutNow, msource |-> i, mdest |-> j, mterm |-> t
]

\* [clusterRaftSendMeet] TODO: match name
MsgMeet     == "MEET"
MeetMsgs    == [
    mtype : {MsgMeet}, 
    msource : Server, 
    mdest : Server, 
    msingleton : BOOLEAN
]
MakeMeetMsg(i, j, single) == [
    mtype |-> MsgMeet, msource |-> i, mdest |-> j, msingleton |-> single
]

\* [clusterRaftSendBare] TODO: match name

MsgAddMe        == "ADD_ME"
MsgWelcome      == "WELCOME"
MsgMeetRejected == "MEET_REJECTED"
BareMsgs        == [
    mtype : {MsgAddMe, MsgWelcome, MsgMeetRejected},
    msource : Server, 
    mdest : Server
]
MakeBareMsg(ty, i, j) == [
    mtype |-> ty, msource |-> i, mdest |-> j
]

\* [clusterRaftSendProposal] TODO: match name
MsgPropose  == "PROPOSE"
ProposeMsgs == [
    mtype : {MsgPropose}, 
    msource : Server, 
    mdest : Server,
    mentry : Proposals
]
MakeProposeMsg(i, j, p) == [
    mtype |-> MsgPropose, msource |-> i, mdest |-> j, mentry |-> p
]

\* [clusterRaftProcessPropose] TODO: match name
MsgReject           == "REJECT"
RejConflict         == "conflict"
RejRejected         == "rejected"
RejTransfer         == "transfer"
RejectReasons       == {RejConflict, RejRejected, RejTransfer}
RejectMsgs == [
    mtype : {MsgReject}, 
    msource : Server, 
    mdest : Server,
    mreason : RejectReasons, 
    mentry : Proposals
]
MakeRejectMsg(i, j, reason, p) == [
    mtype |-> MsgReject, msource |-> i, mdest |-> j, mreason |-> reason, mentry |-> p
]

\* INSTALL_SNAPSHOT
MsgInstallSnapshot  == "INSTALL_SNAPSHOT"
SnapshotMsgs        == [
    mtype : {MsgInstallSnapshot},   \*
    msource : Server,               \*
    mdest : Server,                 \*
    mterm : Nat,                    \*
    mlastIndex : Nat,               \* sender's commitIndex
    mlastTerm : Nat,                \* sender's term at commitIndex
    mmembers : SUBSET Server,       \* sender's applied topology (node lines)
    mvoters : SUBSET Server,        \* sender's applied topology (node lines)
    mprefix : Seq(Entries)          \* sender's log[:mlastIndex]
]
MakeSnapshotMsg(i, j, t, lastIdx, lastTerm, mems, vots, prefix) == [
    mtype |-> MsgInstallSnapshot, msource |-> i, mdest |-> j, mterm |-> t,
    mlastIndex |-> lastIdx, mlastTerm |-> lastTerm, mmembers |-> mems,
    mvoters |-> vots, mprefix |-> prefix
]

\* We distinguish between core messages (part of MVP) and staged messages (further investigation)
MsgsCore == VoteReqMsgs 
            \union VoteRespMsgs 
            \union AEMsgs 
            \union AEAckMsgs
            \union TimeoutNowMsgs

MsgsStaged == MeetMsgs 
            \union BareMsgs 
            \union ProposeMsgs 
            \union RejectMsgs
            \union SnapshotMsgs

Messages == MessagesV0 \union MsgsStaged

\* DEVIATION FLAGS ------------------------------------------------------------
\* Each flag below is a deviation from the raft paper for testing
\* It will be expanded to enable future behaviour investigations
CONSTANTS 
    AckLastIndex,           \* AE_ACK reports last index, not prev + len(entries)
    FollowerCommitLast,     \* Follower commit is based on last log index not last new entry
    ConfigOnAppend,         \* Contrast with config-on-apply
    ConfigGuard,            \* See below, when can a leader propose a voter change
    NoopOnElection,         \* New leader appends NOOP on being elected
    DelVoterReadsLeader,    \* DEL_VOTER entry is skipped if target is leader
    LeaderSelfCount         \* AE_ACK commit scan counts the leader not in its own voter set

ASSUME  \A f \in {AckLastIndex, FollowerCommitLast, ConfigOnAppend,
                    NoopOnElection, DelVoterReadsLeader, LeaderSelfCount} :
           f \in BOOLEAN

\* ConfigGuard (enum)
\* Controls when the leader can propose a voter change in the log
GuardNone       == "None"       \* No guard, any number of voter changes can be in flight
GuardNoPending  == "NoPending"  \* Refuse while leader's log holds a voter change beyond commit
GuardEtcd       == "Etcd"       \* Matches etcd/raft, blocks until everything leder held when elected is applied
ConfigGuards    == {GuardNone, GuardNoPending, GuardEtcd}
ASSUME ConfigGuard \in ConfigGuards

(*  SERVER STATE --------------------------------------------------------------

    X

 *)

\*
VARIABLE messages

\* Per-server state that survives Restart (persisted in nodes.conf).
VARIABLE currentTerm
VARIABLE votedFor
VARIABLE log
VARIABLE commitIndex
VARIABLE voters

persistentVars == <<currentTerm, votedFor, log, commitIndex, voters>>

\* Per-server state reset by Restart (except `leader`, see below)
VARIABLE role
VARIABLE leader
VARIABLE preVotes
VARIABLE votes
VARIABLE nextIndex
VARIABLE matchIndex
VARIABLE replicating
VARIABLE pendingConfIndex

\*
volatileVars == <<role, leader, preVotes, votes, nextIndex, matchIndex,
                replicating, pendingConfIndex>>

VARIABLE members
VARIABLE deferredMeets
VARIABLE pending
VARIABLE transferTarget, transferSent
VARIABLE firstIndex

stagedVars   == <<members, deferredMeets, pending, transferTarget, transferSent, firstIndex>>

\*
VARIABLE committed

vars == <<messages, persistentVars, volatileVars, committed, stagedVars>>

(*  HELPERS -------------------------------------------------------------------

    X

 *)

\* Generic
Min(s) == CHOOSE x \in s : \A y \in s : x <= y
Max(s) == CHOOSE x \in s : \A y \in s : x >= y

\* Log indexing
LastIndex(xlog) == Len(xlog)
LastTerm(xlog)  == 
    IF Len(xlog) = 0 
    THEN 0 
    ELSE xlog[Len(xlog)].term

TermAt(xlog, k) == 
    IF k = 0 \/ k > Len(xlog) 
    THEN 0 
    ELSE xlog[k].term

\* Voting
ApplyVoters(vs, ldr, e) ==
    CASE e.type = EntAddVoter -> vs \union {e.arg}
      [] e.type =  (/\ EntDelVoter   
                    /\ e.arg \in vs 
                    /\ Cardinality(vs) > 1
                    /\ ~(DelVoterReadsLeader /\ e.arg = ldr))
                -> vs \ {e.arg}
      [] OTHER  -> vs

RECURSIVE FoldVoters(_, _, _, _, _)
FoldVoters(vs, ldr, xlog, from, to) ==
    IF from > to THEN vs
    ELSE FoldVoters(ApplyVoters(vs, ldr, xlog[from]), ldr, xlog, from + 1, to)

\* Message management
WithMessage(m, msgs) ==
    IF m \in DOMAIN msgs THEN [msgs EXCEPT ![m] = @ + 1]
    ELSE msgs @@ (m :> 1)

WithoutMessage(m, msgs) ==
    IF m \in DOMAIN msgs THEN
        IF msgs[m] <= 1 THEN [x \in DOMAIN msgs \ {m} |-> msgs[x]]
        ELSE [msgs EXCEPT ![m] = @ - 1]
    ELSE msgs

RECURSIVE AddAll(_, _)
AddAll(S, msgs) ==
    IF S = {} THEN msgs
    ELSE LET m == CHOOSE x \in S : TRUE
         IN AddAll(S \ {m}, WithMessage(m, msgs))

Discard(m) == messages' = WithoutMessage(m, messages)

RECURSIVE BagSum(_, _)
BagSum(msgs, D) ==
    LET
        m == CHOOSE x \in D : TRUE 
    IN
        IF D = {} 
        THEN 0
        ELSE msgs[m] + BagSum(msgs, D \ {m})

InFlight == BagSum(messages, DOMAIN messages)

Local(i) == [
    term |-> currentTerm[i], 
    votedFor |-> votedFor[i], 
    log |-> log[i],
    commit |-> commitIndex[i], 
    voters |-> voters[i], 
    role |-> role[i],
    leader |-> leader[i], 
    preVotes |-> preVotes[i], 
    votes |-> votes[i],
    next |-> nextIndex[i], 
    match |-> matchIndex[i],
    repl |-> replicating[i], 
    pci |-> pendingConfIndex[i]
]

SetLocal(i, s) ==
    /\ currentTerm'      = [currentTerm      EXCEPT ![i] = s.term]
    /\ votedFor'         = [votedFor         EXCEPT ![i] = s.votedFor]
    /\ log'              = [log              EXCEPT ![i] = s.log]
    /\ commitIndex'      = [commitIndex      EXCEPT ![i] = s.commit]
    /\ voters'           = [voters           EXCEPT ![i] = s.voters]
    /\ role'             = [role             EXCEPT ![i] = s.role]
    /\ leader'           = [leader           EXCEPT ![i] = s.leader]
    /\ preVotes'         = [preVotes         EXCEPT ![i] = s.preVotes]
    /\ votes'            = [votes            EXCEPT ![i] = s.votes]
    /\ nextIndex'        = [nextIndex        EXCEPT ![i] = s.next]
    /\ matchIndex'       = [matchIndex       EXCEPT ![i] = s.match]
    /\ replicating'      = [replicating      EXCEPT ![i] = s.repl]
    /\ pendingConfIndex' = [pendingConfIndex EXCEPT ![i] = s.pci]

Eff(s) ==
    IF ConfigOnAppend
    THEN FoldVoters(s.voters, Nil, s.log, s.commit + 1, Len(s.log))
    ELSE s.voters

Size(s) == Cardinality(Eff(s))
Quorum(s) == Size(s) \div 2 + 1 \* clusterRaftQuorum: size/2 + 1.

EffVoters(i)  == Eff(Local(i))
QuorumSize(i) == Quorum(Local(i))

ConfigInFlight(s) ==
    \E k \in (s.commit + 1)..Len(s.log) : s.log[k].type \in ConfigTypes

ConfigAllowed(s) ==
    CASE ConfigGuard = GuardNone      -> TRUE
      [] ConfigGuard = GuardNoPending -> ~ConfigInFlight(s)
      [] ConfigGuard = GuardEtcd      -> s.pci <= s.commit

LogUpToDate(s, mLastTerm, mLastIndex) ==
    IF mLastTerm /= LastTerm(s.log) 
    THEN mLastTerm > LastTerm(s.log)
    ELSE mLastIndex >= LastIndex(s.log)

CanGrantVote(i, s, mLastIndex, mLastTerm) ==
    /\ s.role /= Joiner
    /\ i \in Eff(s)
    /\ LogUpToDate(s, mLastTerm, mLastIndex)

AckIndex(newLog, m) ==
    IF AckLastIndex 
    THEN Len(newLog) 
    ELSE m.mprevLogIndex + Len(m.mentries)

FollowerCommit(s, m) ==
    LET cap ==  IF FollowerCommitLast 
                THEN Len(s.log)
                ELSE Min({m.mprevLogIndex + Len(m.mentries), Len(s.log)})
        c   == Min({m.mcommitIndex, cap})
    IN  IF c > s.commit THEN c ELSE s.commit


Init ==
    /\ messages    = [m \in {} |-> 0]
    /\ currentTerm = [i \in Server |-> 1]
    /\ votedFor    = [i \in Server |->
                        IF InitLeader /= Nil /\ i \in InitVoters THEN InitLeader ELSE Nil]
    /\ log         = [i \in Server |-> << >>]
    /\ commitIndex = [i \in Server |-> 0]
    /\ voters      = [i \in Server |-> InitVoters]
    /\ role        = [i \in Server |->
                        CASE i = InitLeader     -> Leader
                          [] i \in InitVoters   -> Follower
                          [] OTHER              -> Learner]
    /\ leader      = [i \in Server |-> InitLeader]
    /\ preVotes    = [i \in Server |-> 0]
    /\ votes       = [i \in Server |-> 0]
    /\ nextIndex   = [i \in Server |-> [j \in Server |-> 1]]
    /\ matchIndex  = [i \in Server |-> [j \in Server |-> 0]]
    /\ replicating = [i \in Server |-> [j \in Server |-> FALSE]]
    /\ pendingConfIndex = [i \in Server |-> 0]
    /\ committed   = {}
    \* staged
    /\ members        = [i \in Server |-> Server]
    /\ deferredMeets  = [i \in Server |-> {}]
    /\ pending        = [i \in Server |-> {}]
    /\ transferTarget = [i \in Server |-> Nil]
    /\ transferSent   = [i \in Server |-> FALSE]
    /\ firstIndex     = [i \in Server |-> 1]

TypeOK ==
    /\ currentTerm      \in [Server -> Nat]
    /\ votedFor         \in [Server -> Server \union {Nil}]
    /\ log              \in [Server -> Seq(Entries)]
    /\ commitIndex      \in [Server -> Nat]
    /\ voters           \in [Server -> SUBSET Server]
    /\ role             \in [Server -> Roles]
    /\ leader           \in [Server -> Server \union {Nil}]
    /\ preVotes         \in [Server -> Nat]
    /\ votes            \in [Server -> Nat]
    /\ nextIndex        \in [Server -> [Server -> Nat]]
    /\ matchIndex       \in [Server -> [Server -> Nat]]
    /\ replicating      \in [Server -> [Server -> BOOLEAN]]
    /\ pendingConfIndex \in [Server -> Nat]
    /\ committed        \subseteq [index : Nat, entry : Entries]
    /\ members          \in [Server -> SUBSET Server]
    /\ deferredMeets    \in [Server -> SUBSET Server]
    /\ pending          \in [Server -> SUBSET Proposals]
    /\ transferTarget   \in [Server -> Server \union {Nil}]
    /\ transferSent     \in [Server -> BOOLEAN]
    /\ firstIndex       \in [Server -> Nat]
    /\ DOMAIN messages  \subseteq Messages
    /\ \A m \in DOMAIN messages : messages[m] \in Nat \ {0}

StepDownS(s) ==
    [s EXCEPT   !.role      = IF @ \in {Learner, Joiner} THEN @ ELSE Follower,
                !.votes     = 0,
                !.votedFor  = Nil,
                !.leader    = Nil]

MaybeStepDownS(s, t) ==
    IF t > s.term 
    THEN StepDownS([s EXCEPT !.term = t]) 
    ELSE s

ApplyEntry(i, s, e) ==
    LET vs == ApplyVoters(s.voters, s.leader, e)
    IN [s EXCEPT !.voters = vs,
                 !.role   = IF vs = s.voters \/ e.arg /= i THEN @
                            ELSE IF e.type = EntAddVoter THEN Follower
                            ELSE Learner]

RECURSIVE ApplyTo(_, _, _)
ApplyTo(i, s, c) ==
    IF s.commit >= c THEN s
    ELSE ApplyTo(i, [ApplyEntry(i, s, s.log[s.commit + 1]) EXCEPT
                         !.commit = @ + 1], c)

FlushS(i, s) ==
    IF s.role = Leader /\ Size(s) <= 1 /\ Len(s.log) > s.commit
    THEN ApplyTo(i, s, Len(s.log))
    ELSE s

Step(i, s, ldrCommit, out, msgs) ==
    LET f  == FlushS(i, s)
        lo == IF ldrCommit THEN commitIndex[i] + 1 ELSE s.commit + 1
    IN /\ SetLocal(i, f)
       /\ committed' = committed \union
                          {[index |-> k, entry |-> f.log[k]] :
                              k \in lo..f.commit}
       /\ messages' = AddAll(out, msgs)
       /\ UNCHANGED stagedVars

\* STAGED (proposals). clusterRaftPropose
Propose(i, e) == FALSE

\* STAGED (transfer). clusterRaftRequestLeaderTransfer
StartTransfer(i) == FALSE

================================================================================
