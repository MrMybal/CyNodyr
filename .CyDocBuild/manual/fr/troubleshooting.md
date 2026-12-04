---
id: troubleshooting
title: Dépannage et limites
description: Diagnostiquer les paquets, répliques absentes, corrections de mouvement et contraintes de récupération.
section: Manuel
parent: overview
order: 100
sourceRevision: 1
previous: tracing
next: licenses
---

## Le consommateur ne trouve pas une dépendance {#packages}

Placer les préfixes installés de CyNodyr, CySkalyr et CySokl dans `CMAKE_PREFIX_PATH`, pas
leurs sources. Exécuter `python scripts/build.py --install` pour inclure CyTransport dans le
préfixe CyNodyr. L'ancienne installation 0.2.1 omettait cette dépendance ; reconstruire le
paquet 0.2.2 ou ultérieur. Si un répertoire de compilation garde un ancien chemin en cache, en configurer
un nouveau ou passer explicitement le `*_DIR` correspondant. Un consommateur MSVC Debug
exige des dépendances Debug.

## Une entité n'apparaît pas ou évolue trop lentement {#replicas}

Vérifier l'arrivée du client, l'attribution de sa vue, le partage d'une couche de pertinence
et l'emploi de centimètres. Examiner palier de distance, `rangeScale`, budget de bande passante
et métriques transport. L'état complet doit tenir dans un datagramme ; une entité trop grande
n'est pas fragmentée automatiquement. Utiliser `mutate` ou `setState` pour faire avancer sa version.

## Le mouvement corrige sans cesse ou le rewind manque sa cible {#movement}

Employer la même simulation à pas fixe, les mêmes octets d'entrée et le même encodage d'état
des deux côtés. Réconcilier avec le `lastInputTick` de l'entité, écrit atomiquement avec son état.
Rattraper les retards de la boucle serveur à pas fixe ; laisser `ClockSync` converger et tenir
compte du délai d'interpolation pour annoncer le tick d'un tir. Valider et borner le temps de
rewind demandé. Si la simulation n'est volontairement pas identique bit à bit, choisir une
tolérance adaptée dans `statesMatch`.

## Contraintes d'exploitation {#limits}

- Un échec intermittent d'élection P2P a été observé sous charge CPU importante : un survivant
  peut aussi se déclarer hôte. La cause reste inconnue ; exercer la récupération avec votre charge.
- Le mesh a une seule couche de réplication, sans bascule intégrée. La perte d'un SimNode exige
  des changements de zones et une adoption explicites ; l'état adopté peut être ancien.
- L'heure des baux vient de l'appelant. Les nœuds ont besoin d'horloges comparables et d'une
  politique d'expiration. Réacquérir la propriété après adoption ou échec tardif avant de sauvegarder.
- Le P2P envoie toutes les entités à tous les pairs. Requêtes d'intérêt et travail sur les ghosts
  croissent avec le monde ; adapter portées, fréquences et zones au jeu réel.
- `RewindHistory` utilise des sphères. Lissage visuel, hitboxes, authentification des comptes,
  recherche de parties, traversée NAT et évolution des schémas restent à intégrer.
- Les ponts CyKive et SQL/Redis ne sont pas livrés. TLS et les plateformes autres que Windows
  ne sont pas validés pour cette version. Les longues sessions de production et la panne de
  la couche de réplication sortent du périmètre de validation enregistré.

Signaler un problème reproductible dans le [suivi des problèmes](https://github.com/MrMybal/CyNodyr/issues)
avec version, topologie, backend et scénario minimal. Ne pas inclure de clé privée,
d'identifiants d'accès ou de données de compte dans la reproduction.
