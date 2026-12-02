---
id: transport
title: Contrat transport et protocole réseau
description: Comprendre canaux, flux ordonnés, tramage, vérifications de version et limites des messages.
section: Référence
parent: architecture
order: 80
sourceRevision: 1
previous: persistence
next: architecture
---

## Bridge et canaux {#channels}

`SessionBridge` est la seule couche qui appelle CyTransport. Elle traduit les callbacks réseau
en `BridgeEvent` mis en file, livrés par `poll()` sur le thread de tick. Attacher un bridge
par backend : il enregistre les gestionnaires des protocoles qu'il possède.

| Canal de datagrammes | Rôle |
| --- | --- |
| 0 — `Input` | Acquittements des snapshots et entrées client redondantes |
| 1 — `Snapshot` | Mises à jour d'entités du serveur vers le client |
| 2 — `Unreliable` | Ping/pong d'horloge et RPC non fiables |
| 3 — `AuthorityState` | État publié par le pair autoritaire d'une entité |
| 4–6 | Réservés |
| 7 — `Keepalive` | Sondes de présence du bridge |

Le bridge utilise le contrat des backends. Les cibles des régressions enregistrées sont
`CyTransport::Loopback` et `CyTransport::Udp`. TLS n'a pas été exercé pour cette version.
Chiffrement et identité transport authentifiée dépendent du backend choisi ; l'autorisation
des comptes applicatifs reste à la charge du jeu.

## Flux ordonnés et accueil {#streams}

Quatre types de flux utilisent `cynodyr/control/1.0`, `cynodyr/rpc/1.0`, `cynodyr/mesh/1.0`
et `cynodyr/bulk/1.0`. Ils transportent respectivement contrôle, RPC fiables, coordination mesh
et états de migration volumineux. Chaque direction ouvre son flux sortant au premier envoi.
L'ordre est garanti dans un flux, pas entre flux ou avec les datagrammes.

Les messages fiables commencent par une longueur `u32` little-endian suivie du payload.
`SessionBridgeOptions::maxMessageSize` vaut 1 Mio par défaut. Le message d'accueil contient
la signature `CYND`, la **révision 2** et l'identité de l'application. Une application étrangère
ou une révision incompatible est refusée. Le suffixe de flux `/1.0` reste inchangé dans CyNodyr 0.2.

## Encodage et bornes {#encoding}

`ByteWriter` et `ByteReader` encodent entiers et flottants IEEE-754 en little-endian.
`varU` est du LEB128 non signé ; les entiers variables signés utilisent Zigzag. Les blocs
d'octets portent leur taille variable. Un identifiant de pair occupe 32 octets ; une position
mondiale contient trois `f64` en centimètres. Refuser toute donnée tronquée, trop grande ou malformée.

Garder les deltas d'entité sous le maximum du datagramme transport, généralement 1 200 octets.
Les arguments RPC doivent respecter à la fois la borne réseau de 64 Kio et la politique du
gestionnaire. Augmenter une limite d'allocation de payload n'active pas la fragmentation.

`docs/WireProtocolOnCyTransport.md` contient la référence détaillée champ par champ.
Les constantes publiques sont dans `core/Version.h` et `transport/ChannelMap.h`. Utiliser ces
déclarations pour un composant interopérable plutôt que déduire les constantes d'un exemple.
