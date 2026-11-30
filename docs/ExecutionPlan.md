# CyNodyr — Plan d'Architecture & Spécification Complète

> **Document de référence & brief d'implémentation** destiné à guider le développement complet de **CyNodyr** (Moteur Réseau Jeu Vidéo, Server Meshing, P2P, Client–Serveur & Persistance Base de Données Serveur de **Cyngine**), bâti directement au-dessus de **`CyTransport`** (`<cytransport-source>`).

---

## 1. Vision & Positionnement dans l'écosystème Cyngine

**CyNodyr** est un moteur réseau spécialisé **jeu vidéo temps réel et univers persistants**, écrit en **C++20 standalone (licence MIT)** et s'appuyant exclusivement sur le contrat **`CyTransport::CyTransport`** *(aucun socket OS écrit dans `CyNodyr` — 100 % portable sur `CyTransport::Udp`, `CyTransport::Tls` et `CyTransport::Loopback` + `NetworkSim.hpp`)*.

* **Les 4 capacités majeures réunies dans une seule architecture cohérente** :
  1. **3 Topologies natives** :
     * **Client–Serveur Autoritaire** *(FPS, survie, MMO, anti-cheat)*.
     * **P2P / Listen-Server + Host Migration** *(coop / parties privées, autorité distribuée par entité ou hôte + migration transparente si l'hôte coupe)*.
     * **Server Meshing Statique & Dynamique *(LWC `double3` / `SectorCoord`)*** : *Replication Layer* découplée des *SimNodes (DGS)*, **Ghost Entities** aux frontières (interaction/tirs continus entre serveurs voisins), **Seamless Authority Handoff** sans déconnexion client, et **Split / Merge dynamique** de zones sous charge !
  2. **Netcode Temps Réel AAA** :
     * **Interest Management spatial LWC** *(fréquence adaptative 60 Hz proche → 1 Hz lointain, budgets bande passante pilotés par `cytransport::LinkMetrics`)*.
     * **Réplication Delta** *(datagrammes UDP)* & **RPCs autoritaires typés** *(streams fiables `IStream` + `CrossNodeRpc`)*.
     * **Client-Side Prediction, Reconciliation, Rollback**, **Entity Interpolation** et **Lag Compensation (Server Rewind)**.
  3. **Couche Données & Base de Données Serveur (`IDatabaseBackend` asynchrone)** :
     * Zéro requête DB bloquante dans le tick 60 Hz (`AsyncDbService`, *Write-Behind Cache + Dirty Coalescing*).
     * **Transactions atomiques**, **Optimistic Concurrency Control (CAS / versions anti-duplication d'items)** et **Distributed Leases** *(anti split-brain sur Server Meshing)*.
     * Backends intégrés zéro dépendance (`InMemoryDb` + `WalFileDb` crash-safe) + adaptateurs opt-in propres (`SQLite` / `PostgreSQL` / `Redis`).
  4. **Indépendance de base** :
     * Ne dépend **pas** de `Cyveyl`, `CyOrbe`, `Cyphys`, `CyKive` ni `CySokl` pour compiler et passer 100 % de ses tests — tout passe par des interfaces propres (`INetSerializer`, `ISimulationAdapter`, `IDatabaseBackend`), avec ponts optionnels ultérieurs (`CyNodyr::CyKiveCodec`, `CyNodyr::DbSql`).

---

## 2. Standards d'ingénierie (alignés sur `CyDSP` & `CyTransport`)

* **Langage & Build** : CMake **3.24+**, **C++20**, bibliothèques statiques portables exportées via `find_package(CyNodyr CONFIG REQUIRED)`.
* **Dépendance unique de base** : **`CyTransport`** (`<cytransport-prefix>`, `find_package(CyTransport CONFIG REQUIRED)` → `CyTransport::CyTransport`, + `CyTransport::Loopback` et `CyTransport::Udp` pour les tests et exemples).
* **Plateformes cibles** : Windows x64, Linux x64 *(serveurs dédiés)*, macOS (ARM64/x64), Android ARM64.
* **Zéro téléchargement réseau au configure CMake**, zéro exception obligatoire (`Result<T>` / `Status`).
* **Sécurité & Anti-Cheat** : validation stricte de toute trame entrante (bornes, profondeur, rate-limiting par `PeerId`, vérification de propriété avant exécution d'un `ServerRpc`, protection anti-duplication CAS en base de données).
* **Validation opt-in** : `CYNODYR_BUILD_TESTS`, `CYNODYR_BUILD_MEASUREMENTS`, `CYNODYR_SANITIZE_ADDRESS` (OFF par défaut).
* **Licence** : MIT, Copyright © 2026 MrMybal CyberAlien.

---

## 3. Architecture des Cibles CMake & Arborescence

### 3.1 Cibles exportées
| Cible CMake | Rôle | Dépendances |
| --- | --- | --- |
| `CyNodyr::Core` | Protocole jeu sur `CyTransport`, Réplication Delta, Interest Management LWC, RPCs, Prediction/Rollback/Interpolation/Rewind, Topologies Client-Server + P2P/HostMigration + Server Meshing (ReplicationLayer, SimNode, MeshCoordinator, Ghost Entities, Handoff, Split/Merge), `AsyncDbService` + `InMemoryDb` + `WalFileDb`. | `CyTransport::CyTransport` |
| `CyNodyr::CyKiveCodec` *(opt-in, OFF par défaut)* | Implémente `INetSerializer` et le codec DB sur **`CyKive::CyKive`** (`BitStream`, `DeltaCodec`, versioning éternel des données en base). | `CyNodyr::Core`, `CyKive::CyKive` |
| `CyNodyr::DbSql` *(opt-in, OFF par défaut)* | Adaptateurs `IDatabaseBackend` pour `SQLite` / `PostgreSQL` / `Redis` lorsque les libs système sont fournies. | `CyNodyr::Core` (+ lib DB opt-in) |
| `CyNodyr::CyNodyr` | Cible principale (`Core`). | — |

### 3.2 Arborescence du dépôt
```text
CyNodyr/
├── CMakeLists.txt
├── CMakePresets.json
├── LICENSE
├── README.md
├── README.fr.md
├── VERSION.md
├── .clang-format
├── .gitignore
├── cmake/
│   ├── CyNodyrConfig.cmake.in
│   └── toolchains/
├── docs/
│   ├── Architecture.md
│   ├── WireProtocolOnCyTransport.md   # Mapping Datagrammes UDP & Streams IStream CyTransport
│   ├── InterestManagementLwc.md       # Pertinence spatiale double3/SectorCoord & fréquences adaptatives
│   ├── PredictionRollbackAndRewind.md # Client Prediction, Reconciliation, Interpolation, Lag Comp
│   ├── P2pAndHostMigration.md         # Listen-Server, Autorité distribuée, élection & migration
│   ├── ServerMeshing.md               # ReplicationLayer, SimNodes, Ghosts, Handoff, Dynamic Split/Merge
│   ├── ServerDatabasePersistence.md   # AsyncDbService, CAS, Transactions, Leases, WAL, SQL/Redis
│   ├── ConsumerHandoff.md             # Contrat prêt pour Cyngine, CyOrbe, Cyphys, CyPylor, CyKive
│   └── Validation.md
├── include/
│   └── cynodyr/
│       ├── CyNodyr.h                  # Umbrella header
│       ├── core/
│       │   ├── ClockSync.h            # Synchro horloge client/serveur avec compensation RTT/Jitter
│       │   ├── Hash.h                 # XXH64 / RpcId / TypeId déterministes
│       │   ├── NetSerializer.h        # Codec binaire/delta autonome + interface INetSerializer (futur CyKive)
│       │   ├── RateLimiter.h          # Protection anti-flood / anti-cheat par PeerId
│       │   ├── Status.h
│       │   ├── Types.h                # NetEntityId (64-bit), ZoneId, NodeId, Tick, WorldPos (double3), SectorCoord
│       │   └── Version.h
│       ├── transport/
│       │   ├── ChannelMap.h           # Conventions canaux datagrammes (0..7) & protocolIds IStream
│       │   ├── BandwidthBudget.h      # Adaptation débit pilotée par cytransport::LinkMetrics
│       │   └── SessionBridge.h        # Gestion sessions CyTransport, framing, multiplexage, keepalive
│       ├── replication/
│       │   ├── NetEntity.h            # Propriété (authorityNode, ownerPeer), dirty mask, baseline tracking
│       │   ├── InterestGraph.h        # Grille/Octree spatial LWC + Relevance Layers + priorité anti-starvation
│       │   ├── SnapshotCodec.h        # Encodage/décodage Delta-Snapshots avec ACK baseline
│       │   └── RpcRouter.h            # ServerRpc, ClientRpc, MulticastRpc (filtré Interest), CrossNodeRpc
│       ├── realtime/
│       │   ├── SimulationAdapter.h    # Interface ISimulationAdapter (prête pour Cyphys / CyOrbe)
│       │   ├── PredictionBuffer.h     # Client-Side Prediction, inputs redondants & Reconciliation/Rollback
│       │   ├── InterpolationBuffer.h  # Lissage entités distantes (double3 LWC + Quat + extrapolation bornée)
│       │   └── RewindHistory.h        # Lag Compensation (Server Rewind 250-500 ms pour hitscan/raycasts)
│       ├── topology/
│       │   ├── ClientServer.h         # Mode Client–Serveur autoritaire complet
│       │   ├── PeerToPeer.h           # Mode P2P / Listen-Server, autorité par entité & Host Migration
│       │   └── HostSession.h          # Façade unifiée agnostique de la topologie choisie
│       ├── meshing/
│       │   ├── ZoneDirectory.h        # Carte des zones LWC (Aabb3d/SectorCoord -> NodeId), voisins, buffer zones
│       │   ├── GhostManager.h         # Entités Ghost en bordure de zone (lecture/interaction cross-server)
│       │   ├── AuthorityHandoff.h     # Protocole atomique 2-phases (Prepare -> Ack/Switch -> Cleanup)
│       │   ├── DynamicSplitter.h      # Surveillance charge -> Split & Merge dynamique de zones
│       │   ├── ReplicationLayer.h     # Couche de réplication découplée (clients jamais déconnectés!)
│       │   └── SimNode.h              # Nœud de simulation serveur (DGS) connecté à la ReplicationLayer
│       └── database/
│           ├── DatabaseBackend.h      # Interface IDatabaseBackend (get, putCas, del, batchTransaction, query)
│           ├── DistributedLease.h     # Verrous/baux distribués par entité (anti split-brain Server Mesh!)
│           ├── AsyncDbService.h       # File async prioritaire, Write-Behind Cache, Dirty Coalescing
│           ├── InMemoryDb.h           # Backend mémoire intégré (latence & pannes injectables pour CI)
│           └── WalFileDb.h            # Backend local Write-Ahead Log crash-safe (0 dépendance)
├── src/
│   ├── core/
│   ├── transport/
│   ├── replication/
│   ├── realtime/
│   ├── topology/
│   ├── meshing/
│   └── database/
├── examples/
│   ├── ClientServerPredictionDemo.cpp
│   ├── P2pHostMigrationDemo.cpp
│   ├── DynamicServerMeshingDemo.cpp
│   └── ServerDatabasePersistenceDemo.cpp
├── tests/
│   ├── Contracts.cpp                  # Wire framing, NetEntityId, ChannelMap, RateLimiter, Serialization
│   ├── ClientServerNetSimRegression.cpp # CyTransport::Loopback + Udp sous 120 ms ping + 8 % perte + jitter
│   ├── PredictionRollbackRewindRegression.cpp # Réconciliation exacte, interpolation LWC, Server Rewind
│   ├── P2pHostMigrationRegression.cpp # 4 peers -> crash de l'hôte -> élection & continuité sans perte
│   ├── ServerMeshingRegression.cpp    # 2->3 SimNodes: Ghost interaction, traversée frontière, Split/Merge dynamique!
│   ├── DatabasePersistenceRegression.cpp # CAS anti-duplication, transactions atomiques, Lease anti split-brain, crash recovery WAL
│   └── Measurements.cpp               # 500 clients / 50k entités InterestGraph ms/tick, latence Handoff ms, DB ops/s
├── scripts/
│   ├── build.py
│   ├── validate.py
│   └── build_android.py
└── third_party/
    └── manifest.json                  # Vide (consomme uniquement CyTransport)
```

---

## 4. Spécifications Techniques Clés

### 4.1 Mapping Exact sur **`CyTransport`**
| Trafic `CyNodyr` | Primitive `CyTransport` | Comportement |
| --- | --- | --- |
| `ClientInputFrame` (inputs redondants N ticks) | `sendDatagram(channel 0)` | UDP non-fiable sans HoL-blocking ; absorbe jusqu'à 10–15 % de perte |
| `WorldDeltaSnapshot` + ACK baseline | `sendDatagram(channel 1)` | UDP non-fiable ; si perdu, le delta suivant part du dernier baseline ACKit |
| `UnreliableRpc` & `ClockSync` | `sendDatagram(channel 2)` | Latence minimale pour pings, VFX non-critiques, vocaux/emotes |
| `Control` (Join, Handoff, HostMigration) | `openStream("cynodyr/control/1.0", Realtime)` | Fiable ordonné priorité maximale |
| `ReliableRpc` (achats, tirs, interactions) | `openStream("cynodyr/rpc/1.0", High)` | Fiable ordonné avec rate-limiting & validation autoritaire |
| `MeshSync` (ReplicationLayer ↔ SimNodes, Ghosts) | `openStream("cynodyr/mesh/1.0", Realtime)` | Inter-serveurs haute priorité |
| `BulkTransfer` (état initial / gros chunks) | `openStream("cynodyr/bulk/1.0", Background)` | Ne ralentit jamais les snapshots ni les RPCs |

### 4.2 Server Meshing Statique & Dynamique (`meshing/`)
* **Découplage Client ↔ SimNode via `ReplicationLayer`** :
  * Le client maintient **une seule session `CyTransport`** vers la `ReplicationLayer` (qui agrège les vues d'intérêt des `SimNode` pertinents autour du joueur).
  * Lorsqu'un joueur franchit la frontière entre `Zone A (SimNode 1)` et `Zone B (SimNode 2)` :
    1. En entrant dans la *Buffer Zone* (ex. 200 m avant la frontière), `GhostManager` crée un **Ghost** de l'entité sur `SimNode 2` (synchronisé à chaque tick → les joueurs de `SimNode 2` voient déjà arriver le joueur et peuvent interagir/tirer dessus !).
    2. Au franchissement de la frontière, `AuthorityHandoff` exécute un transfert atomique en 2 phases (`Prepare + Lock Lease DB → Transfer Authority + Unacked Inputs → Promote Ghost to Authoritative on SimNode 2 → Demote SimNode 1 to Ghost`).
    3. Le client ne subit **aucune déconnexion, aucun écran de chargement, aucun gel de prédiction** !
* **Dynamic Split & Merge (`DynamicSplitter`)** :
  * `MeshCoordinator` surveille `entityCount` et `tickTimeMs` de chaque `SimNode`.
  * Dépassement du seuil → partitionne dynamiquement l'`Aabb3d` de la zone (coupe médiane équilibrée sur les positions des joueurs) et migre en douceur la moitié des entités vers un `SimNode` libre ; fusionne à nouveau quand la population retombe.

### 4.3 Base de Données Serveur Asynchrone & Anti-Duplication (`database/`)
* **Jamais de blocage sur le tick 60 Hz** : toutes les opérations passent par `AsyncDbService` (workers dédiés + callbacks traités en début de tick).
* **Protection Anti-Duplication & Anti Split-Brain** :
  * **CAS (`putCas(table, key, expectedVersion, blob)`)** : toute sauvegarde échoue proprement avec `VersionConflict` si un autre nœud a écrit entre-temps.
  * **Transactions Atomiques (`batchTransaction`)** : un échange d'objet entre Joueur A et Joueur B réussit **tout ou rien** (impossible de dupliquer un item en forçant un crash !).
  * **`DistributedLease`** : avant qu'un `SimNode` prenne autorité sur une entité persistante, il acquiert un bail temporaire renouvelé ; en cas de coupure réseau (split-brain), l'ancien nœud perd son bail et ses écritures tardives sont rejetées par la DB !
* **`WalFileDb` intégré** : Write-Ahead Log binaire avec checksums XXH64 + compaction périodique en snapshot → résistant aux crashs brutaux et utilisable out-of-the-box sans installer de serveur SQL.

### 4.4 P2P & Host Migration (`topology/PeerToPeer.h`)
* Supporte **Listen-Server** (hôte autoritaire) et **Autorité Distribuée par Entité** (chaque pair peut détenir l'autorité sur ses entités locales, avec transfert d'autorité propre ex. quand un joueur ramasse un objet physique).
* **Host Migration** : chaque pair reçoit les snapshots récents + l'annuaire des pairs (`PeerId` + adresses). Si l'hôte tombe, élection déterministe du nouvel hôte, reconnexion automatique via `CyTransport`, reprise du dernier tick commun validé !

---

## 5. Feuille de Route par Jalons (Exécution Séquentielle)

Chaque jalon doit compiler sans warnings critiques (`/W4` / `-Wall -Wextra`) et passer 100 % de ses tests sur **`CyTransport::Loopback` ET `CyTransport::Udp`** (avec `NetworkSimConfig`) avant d'entamer le suivant.

### Jalon 0 — Socle Projet, Intégration `CyTransport`, `NetSerializer` & `SessionBridge`
* [ ] Inspecter les vrais headers installés dans `<cytransport-prefix>\include\CyTransport\` (notamment `UdpBackend.hpp`, `LoopbackBackend.hpp`, `NetworkSim.hpp`, `MessageHub.hpp`).
* [ ] Initialiser le dépôt (`LICENSE` MIT © 2026 MrMybal CyberAlien, `CMakeLists.txt`, `CMakePresets.json`, export `CyNodyrConfig.cmake`).
* [ ] Implémenter `core/` (`Types` avec `WorldPos` `double3` & `SectorCoord`, `Hash`, `Status`, `NetSerializer` autonome + `INetSerializer`, `RateLimiter`, `ClockSync`) et `transport/` (`ChannelMap`, `BandwidthBudget`, `SessionBridge`).
* **Validation** : `Contracts.cpp` (connexion `Loopback` + `Udp`, envoi datagrammes & streams, `ClockSync` convergeant sous 120 ms ping + jitter).

### Jalon 1 — Client–Serveur Autoritaire, Interest Management LWC, Réplication Delta & RPCs
* [ ] Implémenter `replication/` (`NetEntity`, `InterestGraph` spatial LWC + Relevance Layers + priorité anti-starvation, `SnapshotCodec` delta + ACK baseline, `RpcRouter` autoritaire) et `topology/ClientServer.h`.
* **Validation** : `ClientServerNetSimRegression.cpp` (1 serveur + 8 clients sur `Loopback` & `Udp` avec **120 ms ping + 8 % perte + 20 ms jitter** via `NetworkSim.hpp` → convergence exacte, respect du budget bande passante, filtrage Interest Management à `10^7` m LWC, anti-flood `RateLimiter`).

### Jalon 2 — Temps Réel : Prediction, Reconciliation/Rollback, Interpolation & Lag Compensation
* [ ] Implémenter `realtime/` (`SimulationAdapter`, `PredictionBuffer` avec inputs redondants & rollback/resim, `InterpolationBuffer` LWC `double3` + `Quat`, `RewindHistory` Server Rewind).
* **Validation** : `PredictionRollbackRewindRegression.cpp` (divergence forcée sous 150 ms ping + 10 % perte → réconciliation exacte sans oscillation ; tir hitscan évalué par Server Rewind touchant exactement la cible en mouvement telle que vue par le client !).

### Jalon 3 — Mode P2P / Listen-Server & Host Migration
* [ ] Implémenter `topology/PeerToPeer.h` (Listen-Server + autorité par entité + transfert d'autorité + élection déterministe & **Host Migration**) et `topology/HostSession.h`.
* **Validation** : `P2pHostMigrationRegression.cpp` (4 pairs actifs sur `Loopback` + `Udp` → arrêt brutal de l'hôte → élection du nouvel hôte en < 1 s → continuité complète de l'état monde et des entités sans perte).

### Jalon 4 — Server Meshing Statique & Dynamique (`ReplicationLayer`, `SimNode`, `GhostManager`, `AuthorityHandoff`, `DynamicSplitter`)
* [ ] Implémenter tout `meshing/` (`ZoneDirectory`, `GhostManager`, `AuthorityHandoff` atomique 2-phases, `DynamicSplitter` Split/Merge, `ReplicationLayer`, `SimNode`).
* **Validation** : `ServerMeshingRegression.cpp` :
  * 1 `ReplicationLayer` + 2 `SimNode` adjacents + clients connectés : un joueur approche la frontière → création du **Ghost** sur le voisin → interaction/RPC cross-boundary réussie → traversée frontière avec **Authority Handoff** (zéro déconnexion client, zéro duplication d'entité).
  * Test **Dynamic Split & Merge** : pic d'entités sur `SimNode 1` → split dynamique vers `SimNode 3` → retour au calme → merge propre !

### Jalon 5 — Couche Base de Données Serveur (`AsyncDbService`, CAS, Transactions, Leases, `WalFileDb`) & Benchmarks
* [ ] Implémenter `database/` (`DatabaseBackend`, `DistributedLease`, `AsyncDbService` avec Write-Behind + Dirty Coalescing, `InMemoryDb` avec latence/pannes simulées, `WalFileDb` crash-safe).
* [ ] Relier `DistributedLease` et flush DB au protocole `AuthorityHandoff` du Server Meshing.
* [ ] Préparer les options CMake `CYNODYR_ENABLE_CYKIVE=OFF` et `CYNODYR_ENABLE_DB_SQL=OFF` (prêtes pour branchement ultérieur `CyKive` + `SQLite`/`PostgreSQL`/`Redis`).
* [ ] Implémenter `DatabasePersistenceRegression.cpp` (test anti-duplication CAS, transaction atomique rollback sur erreur, split-brain rejeté par Lease, récupération exacte après crash simulé sur `WalFileDb`), `Measurements.cpp`, `examples/`, `scripts/` et `docs/ConsumerHandoff.md`.

---

## 6. Consignes Opérationnelles pour l'Agent d'Implémentation

1. **Zéro socket brut dans `CyNodyr`** : tout trafic réseau passe exclusivement par `CyTransport::CyTransport` (`<cytransport-prefix>`). Inspecter les headers réels de `CyTransport` avant d'écrire `SessionBridge`.
2. **Ne jamais bloquer le tick serveur** : toute opération réseau ou base de données est 100 % asynchrone (zéro attente bloquante dans `tick()`).
3. **Intégrité absolue sur le Server Meshing & la DB** : prouver par tests qu'une entité n'est jamais dupliquée ni perdue lors d'un `AuthorityHandoff`, d'un `DynamicSplit`, d'une `HostMigration` ou d'un crash WAL.
4. **Avancer jalon par jalon** : compiler sans warnings critiques (`/W4` / `-Wall -Wextra`) et passer 100 % des tests (sur `Loopback` + `Udp` + `NetworkSim`) du jalon `N` avant d'ouvrir le jalon `N+1`.
