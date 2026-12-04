---
id: tracing
title: Débogage avec CyInsightLib
description: Capturer temps, compteurs et événements de CyNodyr dans la session de l'application.
section: Intégration
parent: overview
order: 95
sourceRevision: 1
previous: architecture
next: troubleshooting
---

## Compiler CyNodyr avec instrumentation {#build}

Le suivi est facultatif et indépendant de l'optimisation. La compilation par défaut
`CYNODYR_TRACE=OFF` ne télécharge, ne configure et ne lie pas CyInsightLib. Les macros et
leurs arguments disparaissent à la compilation. Aucun type CyInsightLib n'entre dans l'API publique.

```sh
python scripts/build.py --build-dir build/trace --trace
```

Cette commande active le suivi uniquement dans CyNodyr et ses exécutables de développement.
Elle ne change pas le mode d'instrumentation de CyTransport, CySkalyr ou CySokl. Leur temps
reste inclus dans la durée des opérations CyNodyr qui les appellent, sans ajout de sondes dans ces dépendances.

CMake réutilise la cible `CyInsightLib::CyInsightLib` existante ou un paquet CyInsightLib 0.1.1
installé. Sinon, il récupère la révision de la version `v0.1.1`
`bc844721f2c1be0d037cc506be4f7d0d921329a4` depuis
[le dépôt GitHub privé](https://github.com/MrMybal/CyInsightLib).
Utiliser le gestionnaire d'identifiants Git habituel ; ne pas placer d'identifiants dans CMake
ou les URL. Le runtime récupéré est partagé. Ses options restent locales pour que CyNodyr
conserve sa bibliothèque statique.

Pour des sources hors ligne, passer `--cyinsightlib-source` au script ou définir
`FETCHCONTENT_SOURCE_DIR_CYINSIGHTLIB` dans CMake. Un paquet installé peut être sélectionné
avec `CyInsightLib_DIR`, `CMAKE_PREFIX_PATH` ou `CYINSIGHTLIB_PREFIX`.

## Capturer un exemple ou un test de régression {#capture}

Les exécutables de développement ne démarrent une session que si `CYNODYR_TRACE_FILE` est
non vide. Choisir un fichier accessible en écriture et distinct par processus. Dans PowerShell :

```powershell
$env:CYNODYR_TRACE_FILE = "$PWD/build/trace/prediction.cytrace"
./build/trace/Release/CyNodyrClientServerPredictionDemo.exe
Remove-Item Env:CYNODYR_TRACE_FILE
```

Avec un générateur à configuration unique, l'exécutable est directement dans `build/trace`.
Ouvrir le `.cytrace` obtenu avec un lecteur CyInsight compatible. Sans cette variable,
aucune session ni fichier n'est créé. Si la capture ne démarre pas, l'exécutable signale
l'erreur puis poursuit son fonctionnement. La session s'arrête après destruction des objets
de simulation et de leurs workers. Les itérations des boucles d'exemple délimitent les frames ;
les ticks de bibliothèque ne le font jamais, car plusieurs terminaux peuvent partager une frame.

## Fournir la session dans votre application {#session}

Lors de l'intégration, récupérer le runtime commun dans l'application racine avant d'ajouter
CyNodyr. Définir `CYNODYR_TRACE=ON` et lier l'application à ce même runtime. L'installation
de CyNodyr est désactivée par défaut en sous-répertoire ; activer `CYNODYR_INSTALL` explicitement
seulement pour préparer un paquet avec les exports de ses dépendances.

L'application possède `cyi::Session`, appelle `Start`, puis l'arrête après fermeture des
portées mesurées et fin des workers. La bibliothèque CyNodyr ne crée pas de session et
n'ouvre pas de fichier de trace. Garder un runtime partagé unique avec des DLL ou plugins.
Sous Windows, les cibles de développement le copient près de leurs exécutables ; une
application consommatrice déploie la même DLL compatible. Sous Linux, prévoir le chemin
du chargeur ou le RPATH. ABI, architecture, runtime C++ et configuration doivent être compatibles.

Utiliser `Session::Read()` pour un affichage en direct hors du travail mesuré ; l'appel peut
allouer. Avec `background_thread=false`, l'application appelle `Pump()`. Fermer les portées
et arrêter la session avant de décharger les modules contenant leurs descriptions statiques.
Voir le [guide d'intégration CyInsightLib](https://github.com/MrMybal/CyInsightLib/blob/main/docs/Integration.md)
pour le cycle de vie complet.

## Mesures disponibles {#measurements}

Les portées portent le préfixe `CyNodyr/` et nomment classe et opération. Elles couvrent
ticks serveur/client, bridge et callbacks, requêtes d'intérêt, encodage/décodage des snapshots,
RPC, prédiction/réconciliation, interpolation, rewind, promotion d'hôte, mises à jour mesh,
transferts, découpage des zones, stockage asynchrone et baux. Le worker de base de données
se nomme `CyNodyr/DatabaseWorker` ; sa portée de travail exclut l'attente inactive.

Les compteurs suivent datagrammes et octets, RPC exécutés, trames refusées et tâches de base
de données soumises, terminées ou refusées. Les jauges indiquent nombre d'entités et profondeur
de file. La profondeur est observée à la soumission ; plusieurs instances partagent le même
site de jauge et seule l'observation récente est affichée. Les compteurs agrègent les instances
du processus. Des marqueurs signalent corrections de prédiction, promotions d'hôte et débuts
ou abandons de transfert. Les avertissements sont des messages techniques fixes : adresses
des pairs, données d'arrivée, arguments RPC, clés de base de données et payloads ne sont pas enregistrés.

Le suivi ajoute un coût de mesure et les buffers bornés peuvent perdre des événements sous
charge. Examiner les compteurs d'événements perdus ou trop grands avant d'interpréter une
capture. Les traces contiennent emplacements source et temps ; les relire avant partage.

## Installer un paquet instrumenté {#package}

Utiliser un préfixe distinct pour le paquet de diagnostic :

```sh
python scripts/build.py --build-dir build/trace --trace --install --prefix build/install-trace
```

Quand cette compilation autonome récupère CyInsightLib, elle installe aussi ses en-têtes,
runtime, licence et paquet CMake. Si un parent ou un paquet installé fournit la dépendance,
son installation et son déploiement appartiennent à l'application. La configuration installée
de CyNodyr expose `CyNodyr_TRACE_ENABLED` et trouve CyInsightLib pour l'édition de liens finale.
Reconstruire le binaire avec `CYNODYR_TRACE=OFF` est nécessaire pour supprimer ses sondes.
