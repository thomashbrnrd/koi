# Koï : lanceur de jeux Switch (macOS, Windows, Linux)

Échanges en français ; code, nouveaux commentaires, commits, notes de version, README et site en anglais. **Fichier relu à chaque action : le garder court.** Règles et commandes seulement.

## Objectif
- Jouer à ses jeux Switch sur la télé, à la manette, sans mot technique : le plus simple possible pour un débutant.
- Koï est séparé de Mako, et a son propre moteur (`engine/`, embarqué dans l'app), qui installe et lance les jeux (`app/prepare.py`) sans jamais avoir besoin de Xcode.
- L'état du moteur et ses défauts : `ENGINE.md` (en anglais), pour ce qui sert à tous les jeux. Chaque jeu travaillé a sa fiche, `engine/games/<jeu>/NOTES.md` : mesures datées, optimisations, fausses pistes. À tenir à jour.
- Les améliorations pour plus tard : `ROADMAP.md` (en anglais).
- **Tout documenter**, en restant humain, lisible et simple : le fonctionnement et son schéma dans `docs/how-it-works.md` et `docs/images/how-it-works.svg`
  (mots de tous les jours, aucun nom de jeu), les détails et mesures dans `ENGINE.md`. Mettre à jour dans le même commit que le changement.

## Règles non négociables
- **Aucun contenu de jeu dans le dépôt** : ni jeu, ni clé, ni pochette. `app/covers.txt` ne contient que des adresses. Les clés ne sont jamais affichées.
- Pas de marque ni de logo Nintendo dans l'interface. Exception : les pochettes des jeux du joueur.
- **Site, README et notes de version : aucun nom de jeu ni pochette** ; dire « a racing game ». Les noms restent dans `ENGINE.md`, les fiches des jeux et la page performance du site.
- **Versions** : construites et publiées par GitHub Actions, jamais depuis un Mac. **Un push sur `main` qui contient un `feat`, un `fix` ou un `perf` publie une version** :
  ne pousser que ce qui est vérifié ; un essai se pousse sur une autre branche.
  Chaque version sort pour Mac, Windows et Linux, ou ne sort pas. Ne pas pousser de changement de `koi.yml` pendant une publication : GitHub la refuse.
- **Commits** : conventionnels, avec leur [gitmoji](https://gitmoji.dev) : `feat(app): ✨ …`, `fix(app): 🐛 …`, `docs: 📝 …`. Le texte d'un `feat`, d'un `fix` ou d'un
  `perf` devient la note de version : ce que le joueur remarque. Vérifié par `tools/hooks/commit-msg` ; après un nouveau clone : `git config core.hooksPath tools/hooks`.
- **Licences** : l'app est MIT, les programmes du moteur GPL-3.0 : l'app les lance, sans jamais se lier à eux.
- Le plus de code commun possible : ce qui dépend du système reste dans `app/shell_*` et `app/release_*`. Rien qui empêche Android plus tard.

## Commandes
- Essayer les trois systèmes sans publier : pousser une branche, `gh workflow run koi.yml --ref <branche>` ; les captures d'écran sont dans ses artefacts.
- Construire (Mac) : `app/build.sh` (bibliothèques du moteur dans `engine/build/env`, voir `engine/README.md`), puis `open build/Koi.app`. Lire un dossier sans fenêtre : `build/Koi.app/Contents/MacOS/Koi --list <dossier>`.
- Textes de l'app : en anglais dans le code (`t('…')`), leur français dans `app/web/words.js`.
- La page seule : `app/web/index.html` s'ouvre dans un navigateur, avec des jeux fictifs.
- Avant un commit : `app/check.sh --fix`.
- Le site (`docs/`, GitHub Pages) : `tools/preview_site.sh`. Son accueil est `docs/README.md`, le README du dépôt ; son menu, la page de l'app sur `main`, jamais une copie.
- Essayer un jeu sans fenêtre ni son (boutons, images, bilan) : `python3 tools/play.py <title ID>` ; sur le PC : `KOI_PC=… python3 tools/play.py --pc <title ID>`. **Regarder les images** : un jeu resté dans un menu est fluide aussi.
- Mesurer un jeu sur un PC, chercher une image en retard : `tools/measure/README.md`.
- Nouveaux jeux dans la liste des pochettes : `app/covers.py`.
