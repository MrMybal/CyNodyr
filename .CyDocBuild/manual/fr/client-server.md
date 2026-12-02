---
id: client-server
title: Connecter un client et un serveur
description: Créer un terminal, attribuer un avatar et exécuter une simulation à pas fixe.
section: Intégration
parent: overview
order: 20
sourceRevision: 1
previous: quickstart
next: replication
---

## Créer et piloter les terminaux {#endpoints}

Inclure `<cynodyr/CyNodyr.h>`. Passer un
`std::shared_ptr<cytransport::ITransportBackend>` initialisé à `GameServer::create` ou
`GameClient::create`. Vérifier le `Result` avant d'accéder à sa valeur, puis vérifier
`listen()` ou `connect()`. Le transport fournit le `PeerId` distant et l'adresse ; CyNodyr
ne découvre pas les serveurs.

Cet exemple suppose que le code CyTransport de l'application a déjà créé `backend` :

```cpp
using namespace cynodyr;
auto created = GameServer::create(backend);
if (!created) { /* signaler created.code() */ return; }
auto server = std::move(created).value();
if (!server->listen("0.0.0.0:22100")) { /* signaler l'échec */ return; }

server->core().callbacks.onClientJoined = [&](const PeerId &peer, NodeId node) {
    EntityData avatar;
    avatar.typeId = typeId("Avatar");
    avatar.owner = node;
    avatar.authority = server->core().config().nodeId;
    const NetEntityId id = server->world().spawn(avatar).id;
    server->core().setViewEntity(peer, id);
};
```

Utiliser `onJoinRequest` pour valider les données d'arrivée avant l'admission. L'authentification
des comptes appartient à l'application. Relier `onClientLeft` au nettoyage des ressources du jeu.

## Conserver un pas fixe {#timestep}

Piloter le serveur à `ServerConfig::tickRate`, 60 par défaut. Pour chaque pas fixe, appeler
`server->tick(monotonicNowUs(), simulate)`. L'appel commence le tick, reçoit les événements
du bridge, invoque `simulate(Tick)` puis réplique le monde obtenu. Après un retard, exécuter
les pas nécessaires pour rattraper le temps écoulé. Le compteur de ticks est l'horloge du
serveur ; sauter des pas rend incohérents l'estimation client, l'interpolation et le rewind.

Appeler régulièrement `GameClient::tick(now)` sur son thread propriétaire. Le client maintient
ses répliques, envoie entrées et acquittements, et estime l'heure serveur. Ses callbacks
`onSpawn`, `onUpdate` et `onDespawn` relient les répliques au rendu ou au monde ECS.

## Envoyer les entrées et appliquer l'état {#inputs}

Échantillonner les commandes une fois par pas de simulation. Encoder des octets compacts et
déterministes, puis appeler `ClientCore::pushInput(inputTick, bytes)` avec un tick strictement
croissant. Une entrée est limitée à 256 octets par défaut. Côté serveur, `onInput` reçoit
chaque entrée livrée une seule fois et dans l'ordre croissant. Valider les octets, simuler,
puis mettre à jour l'avatar et son `lastInputTick` ensemble avec `EntityWorld::mutate`.

`EntityState` contient position, rotation, vitesse et payload opaque. L'application associe
ce payload à ses composants. Préférer `setState` lorsqu'une valeur identique doit éviter
une nouvelle version. L'identifiant d'une entité survit aux transferts et migrations d'hôte ;
ne pas sérialiser un handle ECS local comme si une autre machine pouvait l'utiliser.

Pour une réponse locale immédiate, ajouter [prédiction et réconciliation](doc:realtime).
Poursuivre avec [réplication et RPC](doc:replication) pour la pertinence et les limites des messages.
