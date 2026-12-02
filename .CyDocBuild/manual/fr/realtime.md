---
id: realtime
title: Prédiction, interpolation et rewind
description: Prédire les entrées locales, réconcilier l'état autoritaire et borner le rewind serveur.
section: Intégration
parent: client-server
order: 40
sourceRevision: 1
previous: replication
next: p2p
---

## Prédire une entité contrôlée {#prediction}

Implémenter `ISimulationAdapter` : `applyInput` avance d'un pas fixe ; `saveState` et
`restoreState` encodent exactement l'état répliqué dans le payload. La même simulation
s'exécute sur le serveur. `statesMatch` compare les octets par défaut ; définir une tolérance
adaptée si la simulation n'est pas identique bit à bit entre machines.

```cpp
PredictionBuffer prediction(adapter);
Status predicted = prediction.predict(inputTick, input);
if (predicted) core.pushInput(inputTick, input);
// À l'arrivée de la réplique possédée :
auto result = prediction.reconcile(replica.data.lastInputTick,
                                   replica.data.state.payload);
```

L'adaptateur doit déjà contenir l'état autoritaire initial. Réinitialiser le buffer lors d'une
réapparition ou d'un remplacement de cet état. Les ticks de `predict` doivent strictement
croître. La capacité par défaut est de 256 entrées en attente ; `BufferFull` suspend la
prédiction sans appliquer l'entrée.

En cas d'écart, la réconciliation restaure l'état autoritaire puis rejoue toutes les entrées
plus récentes. Toujours utiliser **le `lastInputTick` de l'entité**, écrit dans la même mutation
que son état. L'acquittement de l'en-tête du snapshot décrit la réception, pas nécessairement
l'application à cette entité. La redondance des entrées, 12 par défaut, absorbe les pertes
courtes ; une rafale plus longue que cette fenêtre peut encore perdre une entrée.

## Afficher les entités distantes {#interpolation}

Conserver un `InterpolationBuffer` par entité distante. Insérer les transformations avec
`Replica::serverTick` ; échantillonner à `ClientCore::serverTickNow(now) - delayTicks` une fois
l'horloge convergée. Les positions sont interpolées en double précision ; les rotations
utilisent un lerp normalisé sur l'arc le plus court. `recommendedDelay(interval, jitter)`
renvoie `2 * interval + jitter`. Les entités éloignées ont des intervalles plus longs.

La capacité par défaut est de 64 échantillons. L'extrapolation suit la dernière vitesse pendant
6 unités de temps au maximum, avec `secondsPerUnit` à 1/60 par défaut. Examiner `valid`,
`extrapolated` et `clamped` dans le résultat. Lisser visuellement les corrections locales dans le jeu.

## Évaluer un tir sur le serveur {#rewind}

À chaque tick serveur, enregistrer positions et rayons des entités ciblables avec
`RewindHistory::record`, puis appeler `prune`. Une requête de tir peut inclure le tick affiché
par le client. Borner ce tick non fiable avec `clampTime(requested, now)` avant `raycast`.
L'horizon par défaut est de 30 ticks, soit 500 ms à 60 Hz.

Valider propriété du tireur, origine, direction et cadence dans le gestionnaire RPC.
Le rewind stocke des sphères englobantes, pas des scènes physiques ou des hitboxes complètes.
Une requête physique précise peut utiliser `positionAt` comme entrée d'un calcul applicatif.

`ClockSync` suppose une latence approximativement symétrique. Conserver la boucle de rattrapage
à pas fixe décrite dans [l'intégration client–serveur](doc:client-server#timestep) ; sauter des
ticks retarde l'horloge du serveur. `examples/ClientServerPredictionDemo.cpp` fournit un programme complet.
