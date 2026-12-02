---
id: replication
title: Réplication et RPC
description: Régler la pertinence, la bande passante, les baselines et les appels distants.
section: Intégration
parent: client-server
order: 30
sourceRevision: 1
previous: client-server
next: realtime
---

## Pertinence et fréquences de mise à jour {#interest}

`InterestGraph` utilise une grille creuse en grandes coordonnées mondiales.
`ServerCore::setViewEntity` suit une entité ; `setView` configure explicitement l'observateur.
Un bit commun de `layerMask` rend une entité visible à un observateur. Utiliser les masques
pour les équipes ou instances et `EntityFlags::AlwaysRelevant` pour l'état global.

| Distance à l'observateur | Fréquence cible par défaut |
| --- | --- |
| Jusqu'à 6 000 cm | 60 Hz |
| Jusqu'à 20 000 cm | 30 Hz |
| Jusqu'à 60 000 cm | 10 Hz |
| Jusqu'à 150 000 cm | 4 Hz |
| Jusqu'à 400 000 cm | 1 Hz |

`rangeScale` multiplie les distances de l'observateur. `leaveHysteresis` vaut 1,10 par défaut
pour éviter les apparitions répétées à la frontière. Les actualisations d'intérêt sont
réparties entre clients ; `interestRefreshTicks` vaut 4. Les fréquences restent limitées par
la bande passante et la taille des datagrammes. Un monde dense peut nécessiter des portées
plus courtes ou davantage de SimNodes.

## Snapshots et baselines {#snapshots}

L'émetteur calcule un delta depuis la dernière version de l'entité acquittée par ce récepteur,
plutôt que depuis le tick précédent. `XorDeltaSerializer` encode les différences du payload
opaque. La transformation est encodée séparément et sans perte. Si le récepteur perd une
baseline, il demande un état complet ; aucun acquittement ne doit laisser croire qu'une
version indécodable a été appliquée.

`BandwidthBudget` utilise les `LinkMetrics` de CyTransport. `maxSnapshotBytes` vaut 1 200
et `maxPacketsPerTick` vaut 2 par défaut. Une mise à jour d'entité doit tenir dans un
datagramme : aucune fragmentation n'est prévue. Une limite de payload à 4 096 octets ne
signifie pas qu'un tel payload tient dans le paquet par défaut. Réduire l'état ou transférer
les grandes données par un mécanisme applicatif distinct.

## Appels distants {#rpcs}

`RpcRouter` associe des gestionnaires à des identifiants stables `rpcId("Name")`. Choisir
`ServerRpc`, `ClientRpc`, `MulticastRpc` filtré par intérêt ou `CrossNodeRpc` selon la destination.
Une `RpcPolicy` impose propriété, taille d'arguments et coût de débit. Les arguments restent
non fiables : les gestionnaires valident leurs champs et renvoient un `Status` en cas d'échec.

Le bloc d'arguments réseau est limité à 64 Kio ; la limite d'un gestionnaire vaut 1 024 octets
par défaut. Les appels non fiables doivent aussi tenir dans leur datagramme. Les appels fiables
utilisent un flux ordonné ; aucun ordre n'est garanti entre flux distincts. Donner aux actions
non fiables répétées un identifiant applicatif si elles doivent s'exécuter une seule fois.

`ServerCore` et `ClientCore` acceptent un `INetSerializer` personnalisé. Les façades actuelles
utilisent le codec par défaut ; un autre codec nécessite de piloter les cores directement.
Le pont CyKive n'est pas livré. Voir le [contrat transport](doc:transport) et
la [carte des API publiques](doc:architecture#api).
