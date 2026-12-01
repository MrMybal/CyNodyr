# CyNodyr

**Le moteur réseau jeu vidéo de Cyngine** : client–serveur, pair-à-pair avec migration d'hôte, et
server meshing statique ou dynamique, avec le netcode temps réel et une couche base de données
serveur asynchrone. C++20, MIT, bibliothèques statiques.

CyNodyr n'ouvre aucun socket. Il est écrit contre le contrat **CyTransport** et tourne à l'identique
sur `CyTransport::Udp`, `CyTransport::Tls` et `CyTransport::Loopback`. Ses maths sont celles de
**CySkalyr** (déterministes : les mêmes bits sur toutes les machines), dans la convention Cyngine :
+X avant, +Y droite, +Z haut, 1 unité = 1 cm. CyTransport et CySkalyr (avec CySokl) sont ses
seules dépendances ; rien n'est téléchargé à la configuration.

*Read in English: [README.md](README.md).*

## Contenu

| | |
| --- | --- |
| **Trois topologies, une architecture** | **Client–serveur** autoritaire ; **P2P / listen-server** avec autorité par entité et migration d'hôte ; **server meshing** où une `ReplicationLayer` découple les clients des `SimNode` qui simulent le monde. Les trois réutilisent les mêmes `ServerCore` / `ClientCore`. |
| **Réplication** | Interest management spatial en Large World Coordinates (`cyskalyr::DVec3` en centimètres, `cyskalyr::SectorCoord`), fréquences de 60 Hz (proche) à 1 Hz (lointain), snapshots delta sur datagrammes non fiables avec baseline acquittée par entité, budgets de bande passante pilotés par `cytransport::LinkMetrics`. |
| **RPC** | `ServerRpc`, `ClientRpc`, `MulticastRpc` (filtré par l'intérêt) et `CrossNodeRpc`, avec limitation de débit par pair, bornes et vérification de propriété. |
| **Netcode temps réel** | `ClockSync`, `PredictionBuffer` (entrées redondantes, réconciliation, rollback via `ISimulationAdapter`), `InterpolationBuffer`, `RewindHistory` (compensation de latence par rembobinage serveur). |
| **Server meshing** | `ZoneDirectory`, entités fantômes (ghosts) en bordure de zone, `AuthorityHandoff` en deux phases qui ne déconnecte jamais un client, `DynamicSplitter` qui découpe et fusionne les zones sous charge. |
| **Base de données serveur** | `AsyncDbService` (rien ne bloque un tick ; write-behind avec coalescence), compare-and-set contre la duplication d'objets, `batchTransaction` atomique, `DistributedLease` contre le split-brain, et deux backends intégrés : `InMemoryDb` (injection de pannes) et `WalFileDb` (journal write-ahead résistant aux crashs, XXH64). |

## Compilation

Prérequis : CMake 3.24+, un compilateur C++20 (MSVC 19.3x, GCC 11+, Clang 14+), et CyTransport,
CySkalyr 0.7+ et CySokl 0.2 installés (`find_package(... CONFIG)`). Les scripts les trouvent par
`--cytransport-prefix`, `--cyskalyr-prefix`, `--cysokl-prefix`, les variables d'environnement
`*_PREFIX` correspondantes, ou des dépôts voisins (`../<Nom>/build/install`). `--install` compile
CyTransport depuis ses sources (`--cytransport-source`, `CYTRANSPORT_SOURCE`, ou `../CyTransport`,
`../../CyTransport`) et l'installe dans le préfixe de CyNodyr : un CyNodyr installé n'a besoin que
de ce préfixe et de ceux de CySkalyr et CySokl. Ne jamais compiler
avec `-ffast-math`, `/fp:fast` ou `-march=native` : les résultats de CyNodyr doivent être les mêmes
d'une machine à l'autre.

```sh
python scripts/build.py --test                # configure, compile, lance tous les tests
python scripts/build.py --install             # ... puis installe dans build/install
python scripts/validate.py --repeat 3         # la validation complète avant livraison
```

ou à la main :

```sh
cmake -S . -B build/dev -DCMAKE_PREFIX_PATH="<install de cytransport>;<install de cyskalyr>;<install de cysokl>" \
      -DCYNODYR_BUILD_TESTS=ON -DCYNODYR_BUILD_EXAMPLES=ON -DCYNODYR_WARNINGS_AS_ERRORS=ON
cmake --build build/dev --config Release
ctest --test-dir build/dev -C Release --output-on-failure
cmake --install build/dev --config Release --prefix build/install
```

| Option | Défaut | |
| --- | --- | --- |
| `CYNODYR_BUILD_TESTS` | `OFF` | Tests de régression (nécessitent `CyTransport::Loopback` et `CyTransport::Udp`). |
| `CYNODYR_BUILD_EXAMPLES` | `OFF` | Les quatre exemples. |
| `CYNODYR_BUILD_MEASUREMENTS` | `OFF` | `CyNodyrMeasurements`. |
| `CYNODYR_WARNINGS_AS_ERRORS` | `OFF` | `/W4 /WX` ou `-Wall -Wextra -Wpedantic -Werror`. |
| `CYNODYR_SANITIZE_ADDRESS` | `OFF` | AddressSanitizer. |
| `CYNODYR_ENABLE_CYKIVE` | `OFF` | `CyNodyr::CyKiveCodec` — `INetSerializer` sur CyKive (pont pas encore livré). |
| `CYNODYR_ENABLE_DB_SQL` | `OFF` | `CyNodyr::DbSql` — `IDatabaseBackend` sur SQLite/PostgreSQL/Redis (pont pas encore livré). |

Les installations de CyTransport et de CySkalyr ne contiennent en général que la configuration
Release : compiler CyNodyr en `Release`, `RelWithDebInfo` ou `MinSizeRel`. Avec MSVC, un build
`Debug` exige des installations Debug des trois (CySkalyr et CySokl construits depuis leur dernier
commit dans un `build/deps/` à soi).

## Utilisation

```cmake
find_package(CyNodyr CONFIG REQUIRED)
find_package(CyTransport CONFIG REQUIRED COMPONENTS Udp)   # l'application choisit le backend
target_link_libraries(jeu PRIVATE CyNodyr::CyNodyr CyTransport::Udp)
```

```cpp
#include <cynodyr/CyNodyr.h>
using namespace cynodyr;

auto server = GameServer::create(backend).value();          // n'importe quel cytransport::ITransportBackend
server->listen("0.0.0.0:22100");
server->core().callbacks.onClientJoined = [&](const PeerId &peer, NodeId node) {
    EntityData avatar;
    avatar.owner = node;
    avatar.authority = server->core().config().nodeId;
    server->core().setViewEntity(peer, server->world().spawn(avatar).id);
};
for (;;) {                                                   // 60 Hz
    server->tick(monotonicNowUs(), [&](Tick) { /* simulation : world().mutate(...) */ });
}
```

`examples/` contient quatre programmes exécutables (ajouter `--udp` pour de vrais sockets sur
127.0.0.1) : `ClientServerPredictionDemo`, `P2pHostMigrationDemo`, `DynamicServerMeshingDemo`,
`ServerDatabasePersistenceDemo`.

## Documentation

La documentation technique est en anglais, dans [docs/](docs/) :
[Architecture](docs/Architecture.md),
[protocole sur CyTransport](docs/WireProtocolOnCyTransport.md),
[interest management LWC](docs/InterestManagementLwc.md),
[prédiction, rollback et rewind](docs/PredictionRollbackAndRewind.md),
[P2P et migration d'hôte](docs/P2pAndHostMigration.md),
[server meshing](docs/ServerMeshing.md),
[persistance base de données](docs/ServerDatabasePersistence.md),
[contrat pour les consommateurs](docs/ConsumerHandoff.md),
[validation](docs/Validation.md).
Le cahier des charges d'origine est [docs/ExecutionPlan.md](docs/ExecutionPlan.md).

## Licence

MIT — Copyright © 2026 MrMybal CyberAlien. Voir [LICENSE](LICENSE).
