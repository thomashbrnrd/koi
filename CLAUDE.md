# Koï : lanceur de jeux Switch (macOS, puis Windows)

Échanges et commits en français ; code et nouveaux commentaires en anglais. **Fichier relu à chaque action : le garder court.** Règles et commandes seulement.

## Objectif
- Jouer à ses jeux Switch sur la télé, à la manette, sans mot technique : le plus simple possible pour un débutant.
- Koï est séparé de Mako, et ne concurrence pas nxnative : il présente les jeux, les prépare et les lance avec lui (`app/prepare.sh`, version de nxnative fixée en tête).
- Le futur moteur intégré, son état et ses défauts : `ENGINE.md` (en anglais), à tenir à jour.

## Règles non négociables
- **Aucun contenu de jeu dans le dépôt** : ni jeu, ni clé, ni pochette. `app/covers.txt` ne contient que des adresses. Les clés ne sont jamais affichées.
- Pas de marque ni de logo Nintendo dans l'interface. Exception : les pochettes des jeux du joueur, et celles que le site montre par un lien.
- **Versions** : construites et publiées par GitHub Actions, jamais depuis un Mac. **Un push sur `main` qui contient un `feat`, un `fix` ou un `perf` publie une version** :
  ne pousser que ce qui est vérifié ; un essai se pousse sur une autre branche.
- **Commits** : conventionnels, avec leur [gitmoji](https://gitmoji.dev) : `feat(app): ✨ …`, `fix(app): 🐛 …`, `docs: 📝 …`. Le texte d'un `feat`, d'un `fix` ou d'un
  `perf` devient la note de version, en français comme l'app et le site : ce que le joueur remarque. Vérifié par `tools/hooks/commit-msg` ; après un nouveau clone : `git config core.hooksPath tools/hooks`.
- Ne rien ajouter qui s'oppose à Windows : ce qui dépend du système reste dans `app/shell_*`.

## Commandes
- Construire : `app/build.sh`, puis `open build/Koi.app`. Lire un dossier sans fenêtre : `build/Koi.app/Contents/MacOS/Koi --list <dossier>`.
- La page seule : `app/web/index.html` s'ouvre dans un navigateur, avec des jeux fictifs.
- Avant un commit : `app/check.sh --fix`.
- Le site (`docs/`, GitHub Pages) : `tools/preview_site.sh`. Son menu est la page de l'app sur `main`, jamais une copie.
- Nouveaux jeux dans la liste des pochettes : `app/covers.py`.
