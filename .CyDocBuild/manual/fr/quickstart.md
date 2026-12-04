---
id: quickstart
title: Compilation et installation
description: Compiler les bibliothèques statiques, installer le paquet CMake et lancer les exemples.
section: Manuel
parent: overview
order: 10
sourceRevision: 3
previous: overview
next: client-server
---

## Prérequis {#requirements}

Utiliser CMake 3.24+, Python 3.10+ pour les scripts et un compilateur C++20. La cible validée
est Windows x64 avec MSVC 19.40. GCC 11+ et Clang 14+ sont les bases de compilation prévues ;
Linux, macOS et Android n'ont pas été validés pour cette version. Un assistant Android existe
dans `scripts/build_android.py` ; sa présence ne constitue pas une distribution Android testée.

Installer d'abord CyTransport, CySkalyr 0.7+ et CySokl 0.2+. Les dépendances de référence de
la 0.2.4 sont CyTransport 0.1.2, CySkalyr 0.12.0 et CySokl 0.3.1. La configuration CMake par défaut ne télécharge rien.
Le [suivi CyInsightLib](doc:tracing) facultatif peut récupérer son runtime de diagnostic figé.
Les scripts acceptent `--cytransport-prefix`, `--cyskalyr-prefix`, `--cysokl-prefix`, les variables
`*_PREFIX` correspondantes en majuscules ou des répertoires voisins `<Nom>/build/install`.

## Compiler depuis les sources {#build}

```sh
git clone https://github.com/MrMybal/CyNodyr.git
cd CyNodyr
python scripts/build.py --test
```

Le script configure une compilation Release dans `build/dev`, compile bibliothèque, tests,
exemples et mesures, puis exécute les six suites de régression et les contrôles du suivi. Avec Visual Studio, les exemples
sont dans `build/dev/Release`. Avec un générateur à configuration unique, ils sont dans `build/dev`.

Ne jamais compiler avec `-ffast-math`, `/fp:fast` ou `-march=native`. Le contrat mathématique
exige des résultats flottants identiques entre machines. Les dépendances distribuées uniquement
en Release conviennent à `Release`, `RelWithDebInfo` et `MinSizeRel`. Un consommateur MSVC Debug
exige aussi des versions Debug de CyTransport, CySkalyr et CySokl.

## Installer et consommer {#install}

```sh
python scripts/build.py --install
```

Cette commande compile CyTransport depuis son dépôt source et l'installe dans le préfixe
`build/install` de CyNodyr avant de compiler CyNodyr contre cette copie. Indiquer ses sources
avec `--cytransport-source`, `CYTRANSPORT_SOURCE` ou un dépôt voisin `CyTransport`.
Le consommateur doit placer les préfixes de CyNodyr, CySkalyr et CySokl dans `CMAKE_PREFIX_PATH`.
Le lecteur local complet est installé par défaut dans
`<préfixe>/share/doc/CyNodyr/Documentation/Documentation.html` ; la variable CMake
`CMAKE_INSTALL_DOCDIR` permet de changer cet emplacement documentaire.

```cmake
find_package(CyNodyr CONFIG REQUIRED)
find_package(CyTransport CONFIG REQUIRED COMPONENTS Udp)
target_link_libraries(jeu PRIVATE CyNodyr::CyNodyr CyTransport::Udp)
```

Le jeu choisit son transport. `CyNodyr::Core` est l'implémentation statique ;
`CyNodyr::CyNodyr` est la cible d'interface globale. Voir [l'intégration](doc:client-server).

## Lancer une démonstration {#examples}

Lancer `CyNodyrClientServerPredictionDemo`, `CyNodyrP2pHostMigrationDemo`,
`CyNodyrDynamicServerMeshingDemo` ou `CyNodyrServerDatabasePersistenceDemo` depuis le répertoire
de compilation. Les trois premières acceptent `--udp` pour utiliser des sockets sur 127.0.0.1 ;
elles utilisent Loopback par défaut. La démonstration de base de données s'exécute localement
sans backend réseau.

`CYNODYR_BUILD_TESTS`, `CYNODYR_BUILD_EXAMPLES` et `CYNODYR_BUILD_MEASUREMENTS` valent `OFF`
par défaut avec CMake directement. Le script Python les active sauf avec `--libs-only`.
`CYNODYR_WARNINGS_AS_ERRORS` rend les avertissements bloquants. `CYNODYR_SANITIZE_ADDRESS`
active AddressSanitizer. Laisser désactivés les ponts non livrés `CYNODYR_ENABLE_CYKIVE`
et `CYNODYR_ENABLE_DB_SQL`.
