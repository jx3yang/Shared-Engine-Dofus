<p align="center">
  <img src=".github/mark.svg" width="92" alt="Shared Engine">
</p>

<h1 align="center">Shared Engine</h1>
<p align="center"><strong>Un seul moteur Unity pour plusieurs fenêtres de DOFUS 3.</strong></p>
<p align="center">
  <kbd>Bêta ouverte</kbd> &nbsp; <kbd>Windows x64</kbd> &nbsp; <kbd>Projet indépendant</kbd>
</p>

Shared Engine vise à réduire l’empreinte **mémoire, CPU et GPU** quand vous jouez avec plusieurs comptes, tout en appliquant divers ajustements de performances (gestion du ramasse-miettes, multithreading des animations 2D, cadence adaptative des vues en arrière-plan). Jusqu’à huit fenêtres partagent une même instance d’Unity. Chaque compte conserve sa propre vue, et la fenêtre active garde la priorité pour le rendu et le son.

> [!WARNING]
> **Shared Engine est un projet indépendant, sans affiliation avec Ankama. Ankama ne l’approuve pas et ne le soutient pas.**
> L’extension modifie le fonctionnement du client en mémoire. [Ankama interdit les clients modifiés](https://support.ankama.com/hc/fr/articles/201376953-Reconna%C3%AEtre-le-phishing-et-s-en-prot%C3%A9ger) ; son utilisation se fait à vos risques et peut exposer votre compte à une [sanction](https://support.ankama.com/hc/fr/articles/203883193-Les-diff%C3%A9rents-types-de-sanction).
> Le logiciel est fourni « en l’état », sans aucune garantie : les auteurs et contributeurs déclinent toute responsabilité en cas de sanction, dysfonctionnement, perte de données ou tout autre dommage lié à son utilisation.

## Bêta ouverte

La bêta sert à évaluer la **stabilité** et la **compatibilité** sur des machines variées. Les gains de mémoire, de CPU/GPU et de fluidité restent à mesurer pour chaque configuration. Une mise à jour de DOFUS peut rendre l’extension incompatible.

| Plateforme | Disponibilité |
| :--- | :--- |
| Windows 10 et 11 · x64 | Seule version proposée en bêta |
| macOS | Aucune version disponible |
| Linux | Aucune version disponible |

**Vous utilisez macOS ou Linux ?** Rejoignez [le Discord du projet](https://discord.gg/V4t4Xg8Ahz) pour participer aux travaux de portage et aux futurs essais.

> [!NOTE]
> Le dépôt public permet d’exécuter les tests portables, mais **ne compilera pas tel quel** : la compilation complète de `version.dll` nécessite trois fichiers non distribués sur GitHub (`scripts/patch_profiles.py`, `core/profiles/profile-<version>.json` et `core/profiles/symbols-<version>.json` de même version). Ces fichiers sont disponibles sur [le Discord du projet](https://discord.gg/V4t4Xg8Ahz).

## Mesurer une session sous Windows

Avec les prérequis de compilation et les trois fichiers privés, exécutez depuis la racine du dépôt `python -m scripts.build_standalone --profile --out dist/profile`. Cette variante active les mesures locales par défaut et désactive l’échantillonnage de pile. La compilation ordinaire conserve le comportement habituel. La variable `DOFUS_SHARED_PERF=0` désactive les mesures dans les deux variantes.

Après une session, lancez `python -m scripts.perf_summary "<dossier du jeu>/shared-engine-logs"` pour résumer le dernier journal de performances. Vous pouvez aussi indiquer un fichier `shared-engine-perf-*.log` précis. Le résumé regroupe les intervalles de cinq secondes par nombre de fenêtres ouvertes et visibles à la fin de chaque intervalle. Il indique la médiane des FPS, le pire p95 par intervalle, les trames d’au moins 50 ms, le CPU du processus et le pic de mémoire privée.

Les compteurs `SKINS` suivent les mises à jour différées et les reconstructions du rendu personnalisé. Les compteurs `SEQUENCER` indiquent comment le moteur a choisi la session pour les séquences de combat. Un retour au contexte hôte peut être légitime. Ces compteurs ne donnent ni l’identité du joueur ni le nom de l’animation affichée.

Le résumé `combat_activity` conserve les intervalles où au moins un compteur `COMBAT` a progressé. `end_ms` indique la fin de l’intervalle depuis le début des mesures. `placement` et `unresolved_placement` dénombrent les reprises du traitement du placement avec ou sans session identifiée. `spell_effects` compte les créations d’effets demandées, même si un seul sort en déclenche plusieurs. Ces mesures ne signalent pas la fin d’un sort ou d’un tour.

Avec `--profile`, `playback_activity` suit les animations personnalisables des vues secondaires visibles, y compris entre deux rendus en arrière-plan. Après une animation non cyclique, `same` et `changed` comparent l’objet de boucle et son instance avant et après. `moving` indique un changement de trame observé. Après 500 ms sans changement, `held` indique une suspension, une pause ou un blocage à zéro au dernier relevé, et `unchanged` couvre les autres cas, y compris les poses fixes. Une interruption du suivi peut empêcher le classement. Ces compteurs agrégés par intervalle ne permettent pas d’identifier le lanceur, le sort ou le nom de la pose.

Les rubriques `pose_fg_activity` (premier plan) et `pose_bg_activity` (arrière-plan visible) distinguent les changements directs de boucle (`direct`) des retours après une animation non cyclique (`returns`). Les compteurs `single`, `multi` et `unknown` classent ces transitions selon le nombre de trames de la boucle cible. `still_multi` compte les retours sans progression observée pendant 500 ms sur une boucle à plusieurs trames, sans pause explicite au dernier relevé. Les compteurs `clamps` et `holds` indiquent combien de fois le moteur a ajusté le temps des animations personnalisables pour limiter le rattrapage ou attendre le prochain rendu. Un changement de focus réinitialise le suivi.

Avec `--profile`, `pose_events` indique les transitions du premier plan et les rappels de placement, de mise à jour, de chemin et de population par vue. Le numéro `track` est local à une observation continue d’un animateur. La valeur zéro désigne un rappel de la vue, sans attribution à un personnage. Les champs `before` et `after` donnent la longueur des boucles en trames (zéro si inconnue), et `same` compare les objets de boucle et leurs instances. `single_returns` regroupe les retours à une boucle d’une trame et précise, si observé, le délai `multi_after_ticks` avant le passage direct à une boucle de plusieurs trames. Les délais sont exprimés en cycles du moteur. Le journal limite chaque intervalle à 64 événements et compte les omissions dans `dropped`. Ces indices ne permettent pas de nommer une pose ou un sort.

Une transition `uncertain` signale un relevé manquant ou une modification ambiguë de la boucle. Le résumé interrompt alors le calcul du délai de retour, comme en cas de rapport absent, de redémarrage ou de changement de visibilité. Pour les anciens journaux sans numéro de rapport, le calcul se limite à un seul intervalle.

`POSE_WORKERS` compte les calculs terminés et les exceptions interceptées par les travailleurs supplémentaires. Pour isoler le réglage du temps, `SHARED_ANIMATOR2D_PACING=0` conserve les observations de la version de profilage sans modifier les horodatages des animations. La version normale désactive entièrement ce traitement.

`factory_repairs` compte les corrections de contexte lors des appels imbriqués de combat ou de population. Les événements `combat_repair` et `population_repair` distinguent les deux cas, au plus une fois par vue et par cycle pour chaque type. `host_from_view` indique combien de séquences sont revenues au contexte hôte depuis une vue secondaire faute de correspondance. Les changements de contexte du séquenceur sont désormais inclus dans `cbt`. Il faut en tenir compte pour comparer les anciens journaux.

## Partager un retour

Un résultat stable après deux heures nous aide autant qu’un plantage reproductible. Dans une issue GitHub, précisez les versions de Windows, de DOFUS et de Shared Engine, le processeur, la carte graphique, la mémoire vive et le nombre d’écrans.

Indiquez ensuite le nombre de fenêtres, la durée de l’essai et ce qui s’est passé. Par exemple, « Après 45 minutes avec quatre fenêtres, le son reste sur la première quand je passe à la deuxième. »

**Gardez vos données privées.** Écartez les noms de comptes, les chemins personnels, les journaux bruts et les fichiers de vidage mémoire.

---

La [licence MIT](LICENSE) couvre les contributions originales au projet. Elle ne s’étend pas au client DOFUS, aux marques ou aux contenus d’Ankama.
