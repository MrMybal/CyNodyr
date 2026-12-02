---
id: p2p
title: P2P et migration d'hôte
description: Partager l'autorité des entités et restaurer une session coopérative après la perte de l'hôte.
section: Topologies
parent: overview
order: 50
sourceRevision: 1
previous: realtime
next: meshing
---

## Démarrer une session coopérative {#session}

`PeerNode` implémente un serveur hébergé par un joueur : un pair héberge la session, tandis que
chaque entité peut avoir une autorité de simulation différente. Créer chaque pair avec son
backend CyTransport, écouter sur une adresse joignable et annoncer cette adresse aux autres.
L'application fournit l'identité et l'adresse de l'hôte initial ; le rendez-vous et la traversée
NAT ne relèvent pas de CyNodyr.

L'hôte exécute un `ServerCore`, les autres pairs un `ClientCore`. Associer les gestionnaires
RPC dans `P2pCallbacks::onServerCreated` et `onClientCreated`. La migration remplace ces cores
et rappelle ces hooks ; une association faite uniquement au démarrage serait perdue.
`HostSession::hostPeerSession` et `joinPeerSession` proposent les mêmes rôles via une façade commune.

## Distinguer propriétaire et autorité {#authority}

Le propriétaire désigne le pair dont les commandes sont admises. L'autorité désigne celui
qui peut publier l'état de l'entité. Utiliser les demandes P2P de création et de transfert
pour coordonner les changements par l'hôte. Une entité non transférable refuse le transfert.

Ne modifier que les entités sous autorité locale. Au départ d'un pair, la session réattribue
l'autorité de ses entités. Utiliser les callbacks de départ pour le nettoyage propre au jeu ;
ces callbacks s'exécutent après l'application des changements d'autorité.

## Rétablir la session après la perte de l'hôte {#migration}

Les pairs maintiennent un annuaire et des sessions vers les successeurs potentiels. Après la
perte de l'hôte, les survivants choisissent le premier arrivé encore éligible. Le successeur
promeut les répliques dans son monde serveur, conserve les identifiants des participants et
entités, puis fusionne les états de migration reçus. Les versions sont avancées pour empêcher
les anciens paquets de remplacer l'état promu.

Continuer à appeler `tick(now)` pendant la migration. Observer les changements de disponibilité
et d'autorité de session ; le jeu doit tolérer une interruption temporaire et un nouveau core.
Être hôte ne signifie pas avoir autorité sur toutes les entités.

## Limites de conception {#limits}

Le P2P réplique chaque entité à chaque pair ; il vise les petites sessions coopératives.
Il repose sur un hôte, pas sur un protocole de consensus entièrement symétrique. Une destruction
connue seulement de l'ancien hôte juste avant sa perte peut être oubliée. Un échec intermittent
d'élection a aussi été observé sous forte charge CPU ; valider la politique de récupération
du jeu avant déploiement. Voir le [dépannage](doc:troubleshooting#limits).

`examples/P2pHostMigrationDemo.cpp` illustre l'autorité des entités et un changement d'hôte.
Pour un monde persistant réparti entre plusieurs processus, utiliser le [server meshing](doc:meshing).
