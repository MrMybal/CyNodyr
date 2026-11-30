#pragma once

/// @file CyNodyr.h
/// Umbrella header of CyNodyr, the game networking engine of Cyngine.
///
/// CyNodyr is written against the CyTransport contract only: it opens no socket. It runs unchanged
/// on CyTransport::Udp, CyTransport::Tls and CyTransport::Loopback.
///
///   core/         types (NetEntityId, Large World Coordinates), Status/Result, XXH64 ids, the
///                 binary codec and INetSerializer, RateLimiter, ClockSync
///   transport/    SessionBridge (the only code that touches CyTransport), ChannelMap, BandwidthBudget
///   replication/  NetEntity/EntityWorld, InterestGraph, SnapshotCodec (delta + acked baselines),
///                 RpcRouter
///   realtime/     ISimulationAdapter, PredictionBuffer, InterpolationBuffer, RewindHistory
///   topology/     ClientServer (ServerCore, ClientCore, GameServer, GameClient), PeerToPeer
///                 (PeerNode, host migration), HostSession (one facade for all of them)
///   meshing/      ZoneDirectory, GhostManager, AuthorityHandoff, DynamicSplitter,
///                 ReplicationLayer, SimNode
///   database/     IDatabaseBackend, InMemoryDb, WalFileDb, AsyncDbService, DistributedLease
///
/// Rules that hold everywhere
/// --------------------------
/// Errors    No exception is thrown or required: operations return Status or Result<T>.
/// Threads   Everything above SessionBridge is single-threaded and driven by tick()/poll(); the
///           transport's threads never reach game code. AsyncDbService owns one worker thread and
///           hands results back through pump() on the tick thread.
/// Blocking  Nothing called from a tick waits for the network or for a database.
/// Trust     Whatever arrives from a peer is bounded, validated and rate limited before it is used.

#include <cynodyr/core/ClockSync.h>
#include <cynodyr/core/Hash.h>
#include <cynodyr/core/NetSerializer.h>
#include <cynodyr/core/RateLimiter.h>
#include <cynodyr/core/Status.h>
#include <cynodyr/core/Types.h>
#include <cynodyr/core/Version.h>

#include <cynodyr/transport/BandwidthBudget.h>
#include <cynodyr/transport/ChannelMap.h>
#include <cynodyr/transport/SessionBridge.h>

#include <cynodyr/replication/InterestGraph.h>
#include <cynodyr/replication/NetEntity.h>
#include <cynodyr/replication/RpcRouter.h>
#include <cynodyr/replication/SnapshotCodec.h>

#include <cynodyr/realtime/InterpolationBuffer.h>
#include <cynodyr/realtime/PredictionBuffer.h>
#include <cynodyr/realtime/RewindHistory.h>
#include <cynodyr/realtime/SimulationAdapter.h>

#include <cynodyr/topology/ClientServer.h>
#include <cynodyr/topology/HostSession.h>
#include <cynodyr/topology/PeerToPeer.h>

#include <cynodyr/meshing/AuthorityHandoff.h>
#include <cynodyr/meshing/DynamicSplitter.h>
#include <cynodyr/meshing/GhostManager.h>
#include <cynodyr/meshing/ReplicationLayer.h>
#include <cynodyr/meshing/SimNode.h>
#include <cynodyr/meshing/ZoneDirectory.h>

#include <cynodyr/database/AsyncDbService.h>
#include <cynodyr/database/DatabaseBackend.h>
#include <cynodyr/database/DistributedLease.h>
#include <cynodyr/database/InMemoryDb.h>
#include <cynodyr/database/WalFileDb.h>
