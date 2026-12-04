# CyNodyr — versions

La version est définie dans `CMakeLists.txt` (`project(CyNodyr VERSION ...)`) et reproduite
dans `include/cynodyr/core/Version.h`. Le protocole réseau possède sa propre révision,
`kWireProtocolVersion` : les deux extrémités doivent s'accorder pour ouvrir une session.

## Distribution et limites actuelles

La 0.2.4 est distribuée sous forme de sources. Windows x64 / MSVC est la cible validée.
Le [manuel local bilingue](Documentation/Documentation.html#/fr/overview) utilise CyDoc 0.2.0 ;
sa version est indépendante de la bibliothèque C++ et du protocole réseau.

Un échec intermittent d'élection P2P sous charge CPU importante reste non résolu : plusieurs
survivants peuvent se déclarer hôte. Le mesh a une seule couche de réplication sans bascule ;
la récupération d'un SimNode exige une adoption explicite des orphelins et une réacquisition
des baux. Les mises à jour d'entité ne sont pas fragmentées. Les ponts CyKive et SQL/Redis
ne sont pas livrés. Linux, macOS, Android et TLS ne sont pas validés pour cette version.
Voir les [limites](Documentation/Documentation.html#/fr/troubleshooting/limits) et le
[suivi des problèmes](https://github.com/MrMybal/CyNodyr/issues). Aucune liste de bugs numérotés
n'est maintenue ici.

## 0.2.4 — 2026-12-04

Révision réseau 2, inchangée ; aucun changement de source. Reconstruction et validation avec
CySkalyr 0.12.0 (commit a1414a4), CySokl 0.3.1 (commit b9a4545), CyTransport 0.1.2 (commit
4534c80) et, pour la trace facultative, CyInsightLib 0.1.1 ; CySkalyr 0.7 ou ultérieur dans la
branche 0.x reste requis. CySkalyr 0.12.0 ne change aucun résultat de la 0.11 et ajoute seulement
des types que CyNodyr n'utilise pas (`Vec3A`, `Vec3Wide`, `Mat3Wide`) ; son `overlaps` sans
branche des boîtes f32 donne les mêmes réponses, et les boîtes de CyNodyr sont en f64. Préfixes
d'installation reconstruits à partir de zéro.

## 0.2.3 — 2026-12-04

Révision réseau 2, inchangée ; aucun type public ne change. Reconstruction et validation avec
CySkalyr 0.11.1 (commit 24ba251), CySokl 0.3.1 (commit b9a4545) et CyTransport 0.1.2 (commit
4534c80, installé dans le préfixe de CyNodyr) ; CySkalyr 0.7 ou ultérieur dans la branche 0.x
reste requis. CyKive 0.4.1 n'est pas lié (`CYNODYR_ENABLE_CYKIVE` reste désactivé). Préfixes
d'installation reconstruits à partir de zéro.

- **Instrumentation CyInsightLib facultative** (`CYNODYR_TRACE`, désactivée par défaut) du
  réseau, de la réplication, du netcode, du meshing et de la persistance de CyNodyr. Les
  exécutables de développement peuvent capturer des `.cytrace` via `CYNODYR_TRACE_FILE` ; les
  applications consommatrices possèdent la session commune. Voir le
  [guide de suivi](Documentation/Documentation.html#/fr/tracing).
- **CyInsightLib 0.1.1** : `find_package` / `find_dependency(CyInsightLib 0.1.1)`, et la révision
  récupérée est celle de la version `v0.1.1`, `bc844721f2c1be0d037cc506be4f7d0d921329a4`.

## 0.2.2 — 2026-12-01

Révision réseau 2, inchangée ; aucun changement du code de la bibliothèque. **Correction du
paquetage** : l'installation 0.2.1 était introuvable, car `find_dependency(CyTransport)` ne
trouvait pas CyTransport dans les préfixes fournis au consommateur. CyTransport 0.1.1 est
désormais compilé depuis ses sources avec Loopback, Udp et Channels, puis installé dans le
préfixe CyNodyr par `build.py --install`. CyNodyr est compilé contre cette copie.
`CyNodyrConfig.cmake` la cherche après les chemins propres au consommateur. Le contrôle de
paquet ne reçoit plus de préfixe CyTransport séparé et vérifie l'origine de cette dépendance.

## 0.2.1 — 2026-12-01

Révision réseau 2, inchangée. Reconstruction et validation avec CySkalyr 0.10.0, commit
cb58923, CySokl 0.2.0 et CyTransport 0.1.1 ; CySkalyr 0.7 ou ultérieur dans la branche 0.x
reste requis. Aucun changement de source : la 0.10.0 modifie seulement deux fonctions de
pose mondiale de la 0.9.0 que CyNodyr n'appelle pas. Résultats, tailles de paquets et sorties
des exemples sont identiques à la 0.2.0. CyKive 0.4.0 n'est pas lié,
`CYNODYR_ENABLE_CYKIVE` restant désactivé. Préfixe d'installation reconstruit intégralement.

## 0.2.0 — 2026-12-01

Révision réseau 2. Compilation et validation avec CyTransport 0.1.1, CySkalyr 0.8.0 et
CySokl 0.2.0 ; CySkalyr 0.7 ou ultérieur dans la branche 0.x est requis. **Rupture de
compatibilité** : types publics, unités et révision réseau changent ; les terminaux 0.1
et 0.2 se refusent lors du message d'accueil.

- **Mathématiques CySkalyr.** Suppression des types internes de vecteur, quaternion, boîte
  et secteur. L'API utilise `cyskalyr::DVec3` pour les positions, `Quat`, `Vec3`, `DAabb`
  et `SectorCoord`, désormais en `int64`, sans alias de compatibilité. `CySkalyr::CySkalyr`
  est lié publiquement et trouvé par `CyNodyrConfig.cmake`.
- **Convention commune Cyngine** : +X avant, +Y droite, +Z haut, repère main gauche,
  **une unité vaut un centimètre**. Les distances par défaut sont multipliées par 100 :
  paliers d'intérêt 6 000 / 20 000 / 60 000 / 150 000 / 400 000 cm, cellule minimale
  100 cm, marges de ghosts 20 000 / 25 000 cm, hystérésis de transfert 200 cm et
  `minZoneExtent` 5 000 cm. Les secteurs utilisent les 65 536 cm, soit 655,36 m, de
  CySkalyr au lieu de 1 024 m.
- **Révision réseau 2** : même disposition des octets que la révision 1, coordonnées en centimètres.
- **Disposition mémoire** : `EntityState::rotation` vient en premier. Un `Quat` est aligné
  sur 16 octets ; après la position il ajouterait du padding et déclencherait MSVC C4324
  chez les consommateurs. `EntityState` reste à 80 octets sur x64.
- **Déterminisme** : appartenance aux zones, chevauchements, distances, profondeur de
  transfert, cellules d'intérêt, rayon de rewind et arrondi d'horloge utilisent les fonctions
  exactes de CySkalyr : `containsHalfOpen`, `overlapsInterior`, `distanceSquared`,
  `depthInside`, `floorToI64`, `roundToI64`, `intersect(DRay, DSphere)` et `sqrt`.
  Plus de `<cmath>` dans la bibliothèque. Les conversions entières sont définies pour
  toute entrée, avec saturation et zéro pour NaN, au lieu d'un comportement indéfini hors plage.
- **Bits modifiés**, sans référence enregistrée dépendante : `nlerp` du buffer d'interpolation,
  jusqu'à 1,8e-7 par composante, et derniers bits de la distance d'entrée du rayon de rewind.
- **Nouveau** : `cynodyr::libraryFloatEnvironmentIsStrict()`. Un test contrôle cette sonde,
  celles de CySkalyr et `cyskalyr::linkedVersion() == cyskalyr::kCySkalyrVersion`.
- **Compilation** : `scripts/build.py`, `validate.py` et `build_android.py` acceptent
  `--cyskalyr-prefix` et `--cysokl-prefix`, ou `CYSKALYR_PREFIX` / `CYSOKL_PREFIX`, ou les dépôts voisins.
- **Tests et exemples** : centimètres, +Z haut, `cyskalyr::sin`/`cos` et `cysokl::Pcg32`
  remplacent la bibliothèque C et `<random>`.

## 0.1.0 — 2026-11-29

Première version. Révision réseau 1. Compilation et validation avec CyTransport 0.1.1.

- **Core** : types Large World Coordinates (`double3`, `SectorCoord`, `Aabb3d`), `NetEntityId`,
  `Status`/`Result`, XXH64 constexpr, `RpcId`/`TypeId` dérivés des noms, codec binaire,
  interface `INetSerializer`, `RateLimiter` et `ClockSync`.
- **Transport** : `SessionBridge`, seul point d'appel de CyTransport, `ChannelMap` et `BandwidthBudget`.
- **Réplication** : `EntityWorld`, `InterestGraph`, snapshots delta avec baselines acquittées
  par entité et `RpcRouter`.
- **Temps réel** : `ISimulationAdapter`, `PredictionBuffer`, `InterpolationBuffer` et `RewindHistory`.
- **Topologies** : client–serveur autoritaire avec `GameServer` et `GameClient`, P2P avec
  autorité par entité et migration d'hôte via `PeerNode`, façade `HostSession`.
- **Server meshing** : `ReplicationLayer`, `SimNode`, `ZoneDirectory`, `GhostManager`,
  `AuthorityHandoff` en deux phases et `DynamicSplitter`.
- **Base de données** : `IDatabaseBackend`, `InMemoryDb`, `WalFileDb`, `AsyncDbService`,
  `DistributedLease` et `EntityLeaseKeeper`.

Les ponts `CyNodyr::CyKiveCodec` et `CyNodyr::DbSql` ne font pas partie de cette version.
Leurs options CMake et les interfaces correspondantes existent, mais pas les sources des
ponts ; activer une option arrête la configuration avec un message explicite.
