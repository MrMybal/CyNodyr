<table width="100%">
  <tr>
    <td width="300" align="left" valign="top">
      <a href="Documentation/Documentation.html#/fr/overview">Manuel (HTML local)</a><br>
      <a href="https://github.com/MrMybal/CyNodyr">GitHub</a><br><br>
      <sub>README</sub><br>
      <a href="README.md">English</a> · <a href="README.fr.md">Français</a>
    </td>
    <td width="400" align="center" valign="middle">
      <strong>CyNodyr</strong><br><sub>C++20 · Cyngine</sub>
    </td>
    <td width="300" align="right" valign="top">
      <p><sub>Licence de la bibliothèque</sub><br><a href="LICENSE"><strong>MIT</strong></a></p>
      <p><sub>Version</sub><br><a href="VERSION.fr.md"><strong>0.2.4</strong></a><br><strong>Distribution des sources</strong></p>
      <p><sub>Windows x64 validé</sub></p>
    </td>
  </tr>
</table>

<h1 align="center">CyNodyr</h1>

**Le moteur réseau jeu vidéo de Cyngine** : client–serveur, pair-à-pair avec migration d'hôte, et
server meshing statique ou dynamique, avec le netcode temps réel et une couche base de données
serveur asynchrone. C++20, MIT, bibliothèques statiques.

CyNodyr n'ouvre aucun socket. Il est écrit contre le contrat **CyTransport** et tourne à l'identique
sur `CyTransport::Udp`, `CyTransport::Tls` et `CyTransport::Loopback`. Ses maths sont celles de
**CySkalyr** (déterministes : les mêmes bits sur toutes les machines), dans la convention Cyngine :
+X avant, +Y droite, +Z haut, 1 unité = 1 cm. CyTransport et CySkalyr (avec CySokl) sont ses
seules dépendances C++. Le suivi facultatif utilise CyInsightLib ; la configuration par défaut ne télécharge rien.

> **CyNodyr 0.2.4 · Distribution des sources**
>
> Consulter les [notes de version](VERSION.fr.md) et les [limites connues](Documentation/Documentation.html#/fr/troubleshooting/limits).
> Le problème intermittent d’élection P2P sous charge CPU reste non résolu.

## Contenu

| | |
| --- | --- |
| **Trois topologies, une architecture** | **Client–serveur** autoritaire ; **P2P / listen-server** avec autorité par entité et migration d'hôte ; **server meshing** où une `ReplicationLayer` découple les clients des `SimNode` qui simulent le monde. Les trois réutilisent les mêmes `ServerCore` / `ClientCore`. |
| **Réplication** | Interest management spatial en Large World Coordinates (`cyskalyr::DVec3` en centimètres, `cyskalyr::SectorCoord`), fréquences de 60 Hz (proche) à 1 Hz (lointain), snapshots delta sur datagrammes non fiables avec baseline acquittée par entité, budgets de bande passante pilotés par `cytransport::LinkMetrics`. |
| **RPC** | `ServerRpc`, `ClientRpc`, `MulticastRpc` (filtré par l'intérêt) et `CrossNodeRpc`, avec limitation de débit par pair, bornes et vérification de propriété. |
| **Netcode temps réel** | `ClockSync`, `PredictionBuffer` (entrées redondantes, réconciliation, rollback via `ISimulationAdapter`), `InterpolationBuffer`, `RewindHistory` (compensation de latence par rembobinage serveur). |
| **Server meshing** | `ZoneDirectory`, entités fantômes (ghosts) en bordure de zone, `AuthorityHandoff` en deux phases qui ne déconnecte jamais un client, `DynamicSplitter` qui découpe et fusionne les zones sous charge. |
| **Base de données serveur** | `AsyncDbService` (rien ne bloque un tick ; write-behind avec coalescence), compare-and-set contre la duplication d'objets, `batchTransaction` atomique, `DistributedLease` contre le split-brain, et deux backends intégrés : `InMemoryDb` (injection de pannes) et `WalFileDb` (journal write-ahead résistant aux crashs, XXH64). |

---

## Installation

Compiler depuis les sources, puis installer le paquet CMake. Windows x64 / MSVC est la cible
validée ; Linux, macOS, Android et TLS ne sont pas validés pour cette version.

```sh
git clone https://github.com/MrMybal/CyNodyr.git
cd CyNodyr
```

## Compilation et bibliothèques nécessaires

Prérequis : Python 3.10+ pour les scripts, CMake 3.24+, un compilateur C++20 (MSVC 19.3x, GCC 11+, Clang 14+), et CyTransport,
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
| `CYNODYR_TRACE` | `OFF` | Instrumentation CyInsightLib dans CyNodyr uniquement ; [guide de capture](Documentation/Documentation.html#/fr/tracing). |
| `CYNODYR_INSTALL` | Projet racine uniquement | Installer bibliothèques, paquet CMake et documentation. |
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
// Appeler une fois par pas fixe à 60 Hz ; rattraper les retards.
server->tick(monotonicNowUs(), [&](Tick) { /* simulation : world().mutate(...) */ });
```

`examples/` contient quatre programmes exécutables (ajouter `--udp` pour de vrais sockets sur
127.0.0.1) : `ClientServerPredictionDemo`, `P2pHostMigrationDemo`, `DynamicServerMeshingDemo`,
`ServerDatabasePersistenceDemo`.

---

## Licence

MIT — Copyright © 2026 MrMybal CyberAlien. Voir [LICENSE](LICENSE).

| Bibliothèque · source | Licence · conditions | Utilisation / périmètre |
| --- | --- | --- |
| [CyTransport](https://github.com/MrMybal/CyTransport) | [MIT](https://github.com/MrMybal/CyTransport/blob/main/LICENSE) | Dépendance transport C++ ; l'application choisit le backend. Installée avec CyNodyr par le script. |
| [CySkalyr](https://github.com/MrMybal/CySkalyr) | [MIT](https://github.com/MrMybal/CySkalyr/blob/main/LICENSE) | Mathématiques déterministes publiques ; requiert CySokl. |
| [CySokl](https://github.com/MrMybal/CySokl) | [MIT](https://github.com/MrMybal/CySokl/blob/main/LICENSE) | Fondation de CySkalyr. |
| [CyDoc 0.2.0](https://github.com/MrMybal/CyDoc) | [MIT](https://github.com/MrMybal/CyDoc/blob/main/LICENSE) | Lecteur documentaire local, distinct de la bibliothèque C++. |
| [CyInsightLib](https://github.com/MrMybal/CyInsightLib) | [Notices MIT](THIRD_PARTY_NOTICES.md) | Runtime partagé facultatif avec `CYNODYR_TRACE=ON` ; session pilotée par l’application. |
| [OpenSSL 3](https://github.com/openssl/openssl) | [Apache-2.0](THIRD_PARTY_NOTICES.md) | Seulement si l’application active TLS dans CyTransport ; désactivé par le script d’installation. |
| Marked · PrismJS · esbuild | [Notices MIT](THIRD_PARTY_NOTICES.md) | Génération documentaire et contenu compilé ; aucune dépendance d'exécution C++. |

Voir [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) pour les textes complets et le périmètre des dépendances.
Avec TLS, conserver aussi les notices de la distribution OpenSSL effectivement utilisée.

## Documentation et références

Télécharger le dépôt et ouvrir [Documentation/Documentation.html](Documentation/Documentation.html#/fr/overview)
dans un navigateur. Conserver le dossier `Documentation/` complet. Le manuel utilise **CyDoc 0.2.0**,
fonctionne depuis les fichiers locaux et contient des éditions anglaise et française complètes.
Le lecteur de fichiers GitHub affiche la source HTML ; une copie locale ouvre le véritable lecteur.

| Guide | Objet |
| --- | --- |
| [Compilation et installation](Documentation/Documentation.html#/fr/quickstart) | Prérequis, préfixes des paquets, installation et démonstrations. |
| [Client–serveur](Documentation/Documentation.html#/fr/client-server) | Admission, propriété de l'avatar, pas fixe et entrées. |
| [Réplication et RPC](Documentation/Documentation.html#/fr/replication) | Pertinence, fréquences, baselines, bande passante et limites. |
| [Netcode temps réel](Documentation/Documentation.html#/fr/realtime) | Prédiction, réconciliation, interpolation et rewind. |
| [P2P](Documentation/Documentation.html#/fr/p2p) | Autorité des entités et migration d'hôte. |
| [Server meshing](Documentation/Documentation.html#/fr/meshing) | Zones, ghosts, transfert, découpage/fusion et perte d'un nœud. |
| [Persistance](Documentation/Documentation.html#/fr/persistence) | Sauvegardes asynchrones, transactions et baux. |
| [Architecture et API](Documentation/Documentation.html#/fr/architecture) | En-têtes publics, identités, threads et erreurs. |
| [Suivi CyInsightLib](Documentation/Documentation.html#/fr/tracing) | Compilation, captures, sessions en direct et déploiement du runtime. |
| [Dépannage](Documentation/Documentation.html#/fr/troubleshooting) | Symptômes, récupération et limites actuelles. |

Les références de conception détaillées restent dans [docs/](docs/), dont le
[format réseau](docs/WireProtocolOnCyTransport.md) et le [contrat d'intégration](docs/ConsumerHandoff.md).
Voir le [dépôt source](https://github.com/MrMybal/CyNodyr), le [suivi des problèmes](https://github.com/MrMybal/CyNodyr/issues)
et l'[historique des versions](VERSION.fr.md).

<details>
<summary>AI Usage</summary>

[Guide d'intégration documentaire](Documentation/DocAI.md) · [Sources et génération documentaire](.CyDocBuild/README.md).

</details>
