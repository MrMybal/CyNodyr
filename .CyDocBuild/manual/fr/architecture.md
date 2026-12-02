---
id: architecture
title: Architecture et API publiques
description: Trouver les en-têtes publics et comprendre identités, threads et gestion des erreurs.
section: Référence
parent: overview
order: 90
sourceRevision: 1
previous: transport
next: troubleshooting
---

## Carte des API publiques {#api}

Inclure `<cynodyr/CyNodyr.h>` pour l'API globale, ou l'en-tête utile sous `<cynodyr/...>`.
Toutes les déclarations de la bibliothèque sont dans `cynodyr`.

| Groupe d'en-têtes | Principaux types publics | Rôle d'intégration |
| --- | --- | --- |
| `core/` | `Status`, `Result<T>`, `NetEntityId`, `ByteReader`, `ByteWriter`, `INetSerializer`, `ClockSync` | Identifiants, erreurs, encodage et estimation du temps |
| `transport/` | `SessionBridge`, `BandwidthBudget`, `DatagramChannel`, `StreamKind` | Événements transport et catégories de trafic |
| `replication/` | `EntityWorld`, `EntityData`, `InterestGraph`, `SnapshotSender`, `SnapshotReceiver`, `RpcRouter` | État répliqué, pertinence et appels distants |
| `realtime/` | `ISimulationAdapter`, `PredictionBuffer`, `InterpolationBuffer`, `RewindHistory` | Mouvement prédit et vues distantes retardées |
| `topology/` | `ServerCore`, `ClientCore`, `GameServer`, `GameClient`, `PeerNode`, `HostSession` | Composition des sessions |
| `meshing/` | `ReplicationLayer`, `SimNode`, `ZoneDirectory`, `GhostManager`, `AuthorityHandoff`, `DynamicSplitter` | Simulation distribuée |
| `database/` | `IDatabaseBackend`, `InMemoryDb`, `WalFileDb`, `AsyncDbService`, `DistributedLease`, `EntityLeaseKeeper` | Persistance et propriété protégée |

`HostSession` fournit `tick`, `ready`, `isSessionAuthority`, `forEachEntity`, `getEntity`,
`hasAuthority` et `setState` ; les objets propres au rôle restent accessibles via `server()`,
`client()` et `peer()`. Un remplacement de codec utilise le `INetSerializer` accepté par les cores.
Une intégration ECS associe les identifiants réseau aux handles locaux et sérialise les composants
répliqués dans le payload opaque. Une intégration physique implémente `ISimulationAdapter`
pour le petit îlot prédit au lieu de demander à CyNodyr de simuler la physique.

## Identités {#identities}

`PeerId` est l'identité transport. `NodeId` désigne un participant de session ; zéro est invalide.
`NetEntityId::make(allocator, serial)` assemble un nœud allocateur sur 16 bits et un numéro
sur 48 bits. L'identifiant reste stable quand l'autorité change. Seuls les nœuds dont
l'identifiant tient sur 16 bits allouent des entités. `typeId("Avatar")` et `rpcId("Weapon.Fire")`
produisent des identifiants stables dérivés des noms ; utiliser les mêmes noms aux deux extrémités.

`owner` contrôle l'admission des entrées et des RPC réservés au propriétaire. `authority`
contrôle la simulation. `NetEntity::version` augmente quand l'état change ; chaque récepteur
a sa baseline acquittée. Toute mutation locale doit passer par l'API du monde pour que la
réplication voie la nouvelle version.

## Threads et erreurs {#contracts}

Garder monde, cores, associations RPC et objets P2P/mesh sur leur thread de tick. Les callbacks
transport ne font qu'alimenter la file du bridge. Chaque `AsyncDbService` a un worker ; ses
callbacks s'exécutent là où `pump()` est appelé. Un sérialiseur personnalisé doit être déterministe
et utilisable depuis plusieurs threads.

Les opérations renvoient `Status` ou `Result<T>` avec un `ErrorCode`. Un `Status` par défaut
indique un succès. Vérifier le résultat avant `Result::value()` ; lire une valeur en échec
viole sa précondition. `fromTransport` traduit les erreurs transport. Les allocations des
conteneurs standard peuvent encore lever des exceptions même si CyNodyr signale ses propres
échecs sans exception.

Au démarrage, `libraryFloatEnvironmentIsStrict()` peut contrôler l'environnement flottant
compilé de CyNodyr, avec les sondes CySkalyr. Conserver des unités, révisions réseau, noms de
types et schémas applicatifs compatibles entre participants.
