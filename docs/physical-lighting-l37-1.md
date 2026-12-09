# L37.1 — Raccords géométriques de la lightmap

## Cause et correction

Dans L34, `lightmapprojection` choisissait un repère de rectangle minimal et un décalage d’origine pour chaque triangle. `projectlightmaps` allouait ensuite des charts indépendants, y compris pour les triangles issus d’une même face ou d’un raccord en T. `rasterlightmaps` plaçait les échantillons de bord dans la portion du texel couverte par chaque triangle, puis `lightmapdilation` répliquait ses propres texels. Deux côtés d’une diagonale coplanaire pouvaient donc échantillonner des positions différentes, et la reconstruction bilinéaire continuait à suivre la diagonale. Les captures de Justice montrent cette signature. Sauerbraten appelle `setupsurface` sur les sommets de la face avant sa triangulation de rendu. Une face plane partage un repère, et une face pliée peut utiliser deux plans.

Le nouveau découpage retrouve les composantes de triangles coplanaires raccordés par un segment de longueur positive. Il compare le plan orienté, les matériaux et les intervalles des arêtes colinéaires sur la grille octree. Une arête entière peut ainsi rencontrer plusieurs segments issus d’un raccord en T, y compris entre deux VA. Les triangles compatibles partagent un repère orthonormé ancré dans le monde et une seule rasterisation par cellule de chaque tuile. Les triangles hors grille conservent leur projection individuelle. Les angles, les plans séparés et les matériaux distincts ont des charts séparés.

Chaque cellule enregistre son triangle source et ses barycentriques. Le centre du texel prime lorsqu’il est couvert. À la silhouette, la reconstruction utilise un point intérieur de la plus grande portion couverte. La normale géométrique est orientée une fois par triangle à partir des normales de sommets. L’accélération TinyBVH et le bake utilisent tous deux `hmm::authoredindices`. Le rendu et le bake relisent la même projection stockée, les mêmes rectangles et les mêmes références de charts. Les UV HMM proviennent des positions de base, et un triangle généré peut traverser les tuiles de sa surface. Les triangles générés ne sont pas ajoutés au BVH.

Les grandes surfaces se divisent en tuiles dont la grille de lecture se chevauche d’un texel de chaque côté. Le recouvrement retrace les mêmes positions avec les mêmes graines. Le filtrage est limité au rectangle du chart et normalisé par la couverture valide. Les zones vides gardent le comportement de repli du preview. Les atlas Sky et GI sont publiés à la fin de balayages complets, avec au moins une seconde entre deux mises à jour pendant l’accumulation. Les nouvelles passes peuvent rester invisibles jusqu’à la fin du balayage en cours. Les moyennes brutes, la comptabilisation des échantillons nuls et le transport physique utilisent le code existant.

## Diagnostics

Sur une carte chargée, générer le layout avec `/lightmapgenerate`. Activer `/lighting 1; fullbright 0` pour accéder au passage de composition. Les modes suivants affichent le signal de diagnostic à la place de l’éclairage physique.

| Commande | Affichage |
|---|---|
| `/lightmapsignaldebug 0` | Composition habituelle |
| `/lightmapsignaldebug 1` | Constante HDR unitaire relue depuis l’atlas |
| `/lightmapsignaldebug 2` | Gradient analytique XYZ en espace monde, écrit dans l’atlas |
| `/lightmapsignaldebug 3` | Damier UV dans le repère commun |
| `/lightmapsignaldebug 4` | Identifiant du chart |
| `/lightmapsignaldebug 5` | Position monde reconstruite par le bake |
| `/lightmapsignaldebug 6` | Normale géométrique reconstruite |
| `/lightmapsignaldebug 7` | Texel valide en vert, padding en orange, vide en noir |
| `/lightmapsignaldebug 8` | Repli bleu, Sky publié vert, GI publié rouge atténué, signaux combinés jaune-vert |
| `/lightmapsignaldebug 9` | Écart entre la position du gradient lue dans l’atlas et la position rendue. Le rouge sature à une unité monde |
| `/lightmapsignaldebug 10` | Identifiant de la page d’atlas |
| `/lightmapnearest 0` | Lecture bilinéaire |
| `/lightmapnearest 1` | Lecture au texel le plus proche |

Les modes synthétiques remplissent des textures temporaires avec la même disposition et les mêmes UV que les pages physiques. Le gradient évalue la position au centre de la cellule sur le plan, y compris dans le padding. Le mode 5 affiche les positions effectivement reconstruites pour les rayons, qui peuvent être décentrées sur les bords. Le mode 9 compare la position de base à la position dessinée. Avec HMM, il affiche donc aussi le déplacement attendu.

## Validation manuelle

1. Sur Justice, reprendre le plafond près de la sortie et du mur orange. Entrer `/hmm 0; lightmapgenerate; lightmapnearest 0; lightmapsignaldebug 1`. Une face couverte doit rester uniforme. Passer au mode 2 puis au mode 9. Suivre une grande diagonale et traverser un raccord de tuile. Le gradient doit rester continu et le mode 9 doit avoir peu de rouge sur les zones coplanaires intérieures. Utiliser les modes 4 puis 10 pour situer les limites de charts et de pages.
2. Alterner `/lightmapnearest 1` et `/lightmapnearest 0` sur le gradient et le damier. En lecture au plus proche, des marches par texel sont attendues. Revenir au bilinéaire et inspecter les diagonales, les jonctions en T, le bord des ouvertures et les angles du plafond. Les véritables angles doivent rester distincts.
3. Relancer avec `/lightmapsignaldebug 0; lightmapnearest 0; lightmapbakepreview 1; bakelightmaps`. Inspecter la première publication puis une publication plus tardive. Entrer `/gibakedebug 2` pour isoler Sky Lighting et `/gibakedebug 1` pour isoler GI dans la composition texturée. Les pages brutes sont accessibles par `/skybakedebug 2` et `/gibakedebug 4`. Choisir la page avec `/lightmapdebugpage N`. Le mode 8 sur la vue combinée permet de voir où le fallback subsiste.
4. Répéter avec `/hmm 1` et attendre le chargement du relief. Vérifier les modes 2, 4 et 9 sur une surface HMM, puis comparer à `/hmm 0`. Sur Flagstone, vérifier le dallage de la cour et les passages couverts. Les limites de matériau et les changements de plan doivent rester visibles dans les diagnostics d’identifiants. Les diagonales internes des faces planes doivent disparaître du gradient bilinéaire.

## Fichiers et coûts

- `lightmapuv.cpp` regroupe les arêtes, construit les projections et référence les tuiles. `lightmapatlas.cpp` emballe les rectangles avec recouvrement. `lightmapsurface.cpp` détermine le propriétaire des cellules et reconstruit les récepteurs. `lightmap.h`, `lightmapinternal.h` et `lightmap.cpp` portent les nouveaux champs et les comptabilisent.
- `skybake.cpp` reconstruit le bon triangle par texel, publie les balayages complets et écrit Sky au format SLMP version 2 avec les références de charts et les coordonnées projetées par triangle. Le format version 1 décrivait un seul triangle par chart.
- `lightmapdebug.cpp`, `lightmapdebug.cfg` et `direct.cpp` assurent l’affichage et les diagnostics.

Le layout ajoute 8 octets par texel pour le propriétaire et la graine, un polygone projeté par triangle et des tables d’indices. Le recouvrement ajoute des texels de bake aux limites des grandes tuiles. Le regroupement des arêtes ajoute du travail à la génération du layout. Les textures synthétiques sont allouées à la demande et coûtent 4 Mio par page utilisée à 512² en RGBA32F. Le mode HMM peut examiner plusieurs tuiles de la composante. Les géométries avec des positions hors grille, les changements de matériau, et les rapprochements HMM déjà ambigus demeurent des cas distincts à vérifier.

La compilation, la validation visuelle sur Justice et Flagstone, la variante MSAA et les performances restent à vérifier.

## Fin de bake et réglage des contributions

Le HUD affiche le nombre exact de texels restants. Un pourcentage proche de 100 % peut cacher quelques récepteurs sous leur cible. Après 64 rejets consécutifs, un récepteur est signalé séparément. Le bake poursuit les autres récepteurs puis se met en pause si seuls les récepteurs en échec subsistent. `/gibakestatus` donne leur nombre. `/resumegibake` réessaie ces récepteurs en conservant les échantillons acceptés. Le framebuffer de trace couvre désormais jusqu’à 524 288 texels par lot.

`/skybakeintensity 1` et `/gibakeintensity 1` règlent indépendamment les deux contributions du bake dans la composition texturée. Les deux variables flottantes sont persistantes et acceptent de 0 à 16. Par exemple, `/skybakeintensity 0.5; gibakeintensity 1.5` réduit le ciel baked et renforce la GI baked. Le réglage prend effet immédiatement, sans recalculer la lightmap.
