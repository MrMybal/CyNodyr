---
id: meshing
title: Server meshing
description: Répartir un monde en zones et transférer l'autorité sans reconnecter les clients.
section: Topologies
parent: overview
order: 60
sourceRevision: 1
previous: p2p
next: persistence
---

## Assembler le mesh {#setup}

Une `ReplicationLayer` accepte les clients sur un backend client et relie les processus de
simulation sur un backend mesh distinct. Chaque `SimNode` simule ses entités autoritaires
et conserve des ghosts en lecture seule provenant des zones voisines. Les clients utilisent
des connexions `GameClient` ordinaires.

```diagram
{"type":"flow","title":"Connexions clients et simulation","description":"Les clients restent reliés à la couche de réplication pendant que l'autorité passe entre les nœuds de simulation.","nodes":[{"id":"clients","label":"GameClient","x":0,"y":60},{"id":"layer","label":"ReplicationLayer","x":240,"y":60},{"id":"a","label":"SimNode A","x":500,"y":0},{"id":"b","label":"SimNode B","x":500,"y":140}],"edges":[{"from":"clients","to":"layer","label":"Session client"},{"from":"layer","to":"a","label":"Session mesh"},{"from":"layer","to":"b","label":"Session mesh"}]}
```

Attribuer à chaque SimNode un identifiant unique de 1 à `0xFFFF`, différent de celui de la
couche, `0xFFFF` par défaut. Les clients reçoivent des identifiants à partir de `0x10000`.
Attendre l'enregistrement des nœuds avant d'attribuer les zones dans `ZoneDirectory`.
Les bornes sont des `cyskalyr::DAabb` en centimètres, avec une appartenance semi-ouverte
pour qu'une frontière appartienne à une seule zone.

`SimNode::spawn` crée une entité autoritaire sur ce nœud. Définir son `owner` et indiquer
à la couche l'entité contrôlée par le joueur. Piloter couche et nœuds sur leurs threads de tick.
Dans la simulation d'un nœud, ne modifier que les entités pour lesquelles `isAuthoritative(id)` est vrai.

## Ghosts et transfert d'autorité {#handoff}

La marge de ghosts vaut 20 000 cm et leur marge de libération 25 000 cm par défaut. Ils donnent
accès aux états voisins sans accorder l'autorité de simulation. Router les opérations sur les
entités distantes avec `CrossNodeRpc` plutôt que modifier les ghosts.

Quand une entité entre suffisamment dans une autre zone, `AuthorityHandoff` prépare la destination
puis valide le transfert en deux phases. La couche coordonne routage et versions. Le client
conserve sa session et l'identifiant d'entité. Des hooks durables facultatifs permettent de
vider les sauvegardes et transférer un [bail de base de données](doc:persistence#leases) avant
validation. Les chemins d'échec et de timeout rendent l'autorité à une source valide lorsque possible.

## Découper, fusionner et récupérer {#operations}

`DynamicSplitter` peut découper les zones surchargées et les fusionner quand la charge baisse.
Son étendue minimale par défaut vaut 5 000 cm. Il compte les entités, pas seulement les joueurs ;
adapter la politique au coût de simulation plutôt que supposer ce coût proportionnel au nombre.

À la perte d'un nœud, la couche signale `onNodeLost`. L'application modifie les zones puis
appelle `adoptOrphans` ; la récupération n'est pas automatique. L'état adopté est le dernier
envoyé par le nœud perdu. Avec une propriété durable, réacquérir les baux après expiration
avant de sauvegarder. Traiter de même un échec tardif de transfert si la destination a déjà reçu le bail.

Le mesh comporte une seule couche de réplication, sans bascule intégrée de cette couche.
Un nœud mort peut laisser un état ancien ; les ghosts ne remplacent pas un stockage durable.
Voir `examples/DynamicServerMeshingDemo.cpp` pour l'assemblage et le
[dépannage](doc:troubleshooting#limits) pour les contraintes d'exploitation.
