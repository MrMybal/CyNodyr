---
id: persistence
title: Persistance asynchrone
description: Sauvegarder sans bloquer les ticks et protéger les données par versions, transactions et baux.
section: Intégration
parent: overview
order: 70
sourceRevision: 1
previous: meshing
next: transport
---

## Choisir un backend {#backends}

`IDatabaseBackend` définit un stockage clé–valeur synchrone, versionné et utilisable depuis
plusieurs threads. Les enregistrements se trouvent dans des tables nommées sous des clés texte.
`InMemoryDb` fournit ce contrat avec injection de latence et de pannes. `WalFileDb` conserve
les données en mémoire et ajoute les transactions à un journal local. L'application doit
fournir un adaptateur SQL ou Redis ; `CyNodyr::DbSql` n'est pas livré.

```cpp
WalOptions options;
options.sync = WalOptions::Sync::Flush;
auto opened = WalFileDb::open("data/world", options);
if (!opened) { /* signaler opened.code() */ return; }
```

`Sync::None` laisse les écritures dans les buffers de la bibliothèque C. `Flush`, par défaut,
les remet au système pour récupérer après un crash du processus. `Full` demande aussi la
synchronisation sur disque ; la tenue réelle à une coupure dépend du système et du stockage.
La compaction se déclenche à 64 Mio de journal par défaut. Le stockage n'est pas une base
sur disque sans limite : toutes les données résident en mémoire.

## Éviter les mises à jour perdues {#transactions}

`get` renvoie les octets et une version. Passer cette version à `putCas` ou `del` ; une
modification concurrente renvoie `VersionConflict` et exige une relecture puis une nouvelle
décision. `kNoVersion` signifie création seule ; `kAnyVersion` signifie écriture sans condition.
Les versions viennent d'une séquence croissante commune au stockage et ne sont jamais
réutilisées, même après suppression puis recréation.

`batchTransaction` combine `DbOp::put`, `del` et `check`. Les préconditions portent sur l'état
avant transaction ; un échec n'applique rien et peut signaler le premier index en défaut.
Écrire deux fois le même enregistrement est invalide. Utiliser une transaction pour un échange
d'inventaire ou une modification protégée plutôt que des écritures pouvant réussir partiellement.

## Garder le stockage hors du thread de tick {#async}

Soumettre les requêtes à `AsyncDbService`. Son worker appelle le backend ; le thread de tick
appelle `pump()` pour recevoir les résultats. Ne jamais appeler un backend synchrone lent
directement depuis la simulation. Ne pas détruire les objets capturés avant le traitement de
leurs callbacks asynchrones.

Le write-behind regroupe les modifications répétées en moins d'écritures. Il convient lorsque
seul l'état récent compte. Il ne remplace pas une transaction si une action doit être durable
avant son acquittement. Prévoir explicitement vidage et synchronisation à l'arrêt.

## Protéger les écritures distribuées {#leases}

`DistributedLease` accorde une propriété temporaire avec un jeton de version qui clôt les
droits de l'ancien propriétaire. Protéger les écritures avec le jeton courant. Les nœuds
doivent fournir des heures comparables : l'expiration est évaluée avec l'horloge de l'appelant.

`EntityLeaseKeeper` associe sauvegarde d'entité et gestion des baux. Pendant un transfert mesh,
vider l'état durable de la source puis transférer la propriété dans le hook durable. Après un
échec tardif ou l'adoption d'une entité orpheline, vérifier `holds()` puis rappeler `own()`,
en réessayant après expiration du bail perdu. `save()` renvoie `PermissionDenied` jusqu'à
l'obtention de la propriété. Le keeper ne réacquiert pas automatiquement ce bail.

Pour des schémas durables, fournir un codec applicatif versionné. Le fichier
`examples/ServerDatabasePersistenceDemo.cpp` est un exemple exécutable.
