---
id: licenses
title: Licenses and dependencies
description: Identify the application license and the scope of linked and documentation components.
section: Reference
parent: overview
order: 110
revision: 3
previous: troubleshooting
next:
---

## CyNodyr {#application}

CyNodyr is licensed under MIT, copyright © 2026 MrMybal CyberAlien. Keep the copyright and
permission notice with copies or substantial portions of the software. The complete text is
in the repository's `LICENSE` file.

## Component scopes {#components}

| Component | License | Use |
| --- | --- | --- |
| CyTransport 0.1.1 | MIT | Network backend contract; the application selects a backend. Included in the prefix by the install helper. |
| CySkalyr 0.7+ (reference build 0.10.0) | MIT | Public deterministic maths types and functions. |
| CySokl 0.2+ (reference build 0.2.0) | MIT | Foundation required by CySkalyr. |
| CyDoc 0.2.0 | MIT | Generated offline manual reader; not linked into the C++ library. |
| Marked and PrismJS | MIT | Build-time Markdown compilation and syntax highlighting; their outputs appear in the manual. |
| esbuild | MIT | Documentation generation only. |
| CyInsightLib 0.1.0 | MIT | Optional runtime for `CYNODYR_TRACE=ON`; session owned by the application, separate from documentation. |
| OpenSSL 3 | Apache-2.0 | Only for an application enabling the optional CyTransport TLS backend; disabled by the install helper. |

CyDoc needs Node.js 22+ for generation; reading the exported manual needs only a browser.
No mesh, image, video or graph media module is enabled. Three.js is not part of this manual.
The diagram is compiled to SVG.

Full dependency texts for this export are supplied in `DocData/THIRD_PARTY_NOTICES.md`.
When enabling TLS, preserve the notices of the actual OpenSSL distribution. Loopback and UDP
require no external crypto library. The component table
does not replace those license terms.
