---
id: overview
title: CyNodyr
description: Choisir une topologie réseau et intégrer CyNodyr à un jeu C++20.
section: Manuel
order: 0
sourceRevision: 1
next: quickstart
---

CyNodyr 0.2.4 est la bibliothèque réseau de jeu de Cyngine. Elle rassemble réplication, RPC,
netcode temps réel, server meshing et persistance asynchrone. L'application fournit la
simulation et un backend CyTransport. CyNodyr n'ouvre elle-même aucun socket.

## Choisir une topologie {#topologies}

| Besoin | Points d'entrée | Comportement |
| --- | --- | --- |
| Un serveur dédié autoritaire | `GameServer`, `GameClient` | Le serveur simule ; les clients reçoivent les entités pertinentes et envoient les entrées. |
| Une session coopérative avec serveur hébergé par un joueur | `PeerNode` | Les pairs peuvent simuler différentes entités ; un survivant peut devenir hôte. |
| Un monde simulé par plusieurs serveurs | `ReplicationLayer`, `SimNode` | Les clients gardent une connexion pendant que l'autorité des entités passe d'une zone à l'autre. |
| Du code jeu commun à plusieurs rôles | `HostSession` | Une façade pour les rôles serveur dédié, client et pair P2P. |

Les trois topologies réutilisent `ServerCore` et `ClientCore`. Commencer par
la [compilation et l'installation](doc:quickstart), puis [l'intégration client–serveur](doc:client-server).
Ajouter la [prédiction](doc:realtime), le [P2P](doc:p2p), le [meshing](doc:meshing) ou
la [persistance](doc:persistence) selon les besoins du jeu.

## Coordonnées et compatibilité {#coordinates}

Utiliser `cyskalyr::DVec3` pour les positions mondiales, `Quat` pour les rotations, `Vec3` pour
les vitesses, `DAabb` pour les zones et `SectorCoord` pour les secteurs. La convention Cyngine
est **+X avant, +Y droite, +Z haut ; une unité vaut un centimètre**. Les secteurs mesurent
65 536 cm de côté par défaut. Convertir les mètres à la frontière de l'application plutôt
que mélanger les unités dans les données répliquées.

CyNodyr 0.2.4 utilise la **révision 2** du protocole réseau. Un terminal 0.1 utilise des mètres
et la révision 1 ; le message d'accueil refuse cette incompatibilité. Les noms de flux terminés
par `/1.0` sont des identifiants de protocole, pas la révision du format réseau.

## Propriété et exécution {#execution}

`owner` désigne le participant dont les entrées et les RPC réservés au propriétaire sont admis.
`authority` désigne le nœud dont la simulation fournit l'état. Ils peuvent différer.
Conserver les objets accessibles au jeu sur un seul thread de tick. Les callbacks réseau
alimentent une file via `SessionBridge` ; les opérations de base de données s'exécutent sur
un worker distinct et leurs callbacks reviennent pendant `AsyncDbService::pump()`.

Voir [l'architecture et les API publiques](doc:architecture) pour les contrats des objets et
des erreurs, et le [dépannage](doc:troubleshooting) pour les limites actuelles. CyNodyr est
distribuée sous licence MIT ; le périmètre des dépendances figure dans [les licences](doc:licenses).
