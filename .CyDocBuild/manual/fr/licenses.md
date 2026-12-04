---
id: licenses
title: Licences et dépendances
description: Identifier la licence du logiciel et le rôle des composants liés ou documentaires.
section: Référence
parent: overview
order: 110
sourceRevision: 3
previous: troubleshooting
next:
---

## CyNodyr {#application}

CyNodyr est sous licence MIT, copyright © 2026 MrMybal CyberAlien. Conserver le copyright et
la notice d'autorisation avec toute copie ou partie substantielle du logiciel. Le texte complet
figure dans le fichier `LICENSE` du dépôt.

## Périmètre des composants {#components}

| Composant | Licence | Utilisation |
| --- | --- | --- |
| CyTransport 0.1.2 | MIT | Contrat transport ; l'application choisit le backend. Inclus dans le préfixe par le script d'installation. |
| CySkalyr 0.7+ (référence 0.11.1) | MIT | Types et fonctions mathématiques déterministes publics. |
| CySokl 0.2+ (référence 0.3.1) | MIT | Fondation requise par CySkalyr. |
| CyDoc 0.2.0 | MIT | Lecteur du manuel local généré ; aucun lien avec la bibliothèque C++. |
| Marked et PrismJS | MIT | Compilation Markdown et coloration à la génération ; leurs résultats figurent dans le manuel. |
| esbuild | MIT | Génération documentaire uniquement. |
| CyInsightLib 0.1.1 | MIT | Runtime facultatif pour `CYNODYR_TRACE=ON` ; session pilotée par l'application, distinct de la documentation. |
| OpenSSL 3 | Apache-2.0 | Seulement si l’application active le backend TLS facultatif de CyTransport ; désactivé par le script d’installation. |

CyDoc demande Node.js 22+ à la génération ; un navigateur suffit pour lire le manuel exporté.
Aucun module de média mesh, image, vidéo ou graphe n'est activé. Three.js ne fait pas partie
de ce manuel. Le schéma est compilé en SVG.

Les textes complets des dépendances de cet export sont fournis dans `DocData/THIRD_PARTY_NOTICES.md`.
Avec TLS, conserver les notices de la distribution OpenSSL effectivement utilisée. Loopback
et UDP ne demandent aucune bibliothèque cryptographique externe. Le tableau ne remplace
pas ces conditions de licence.
