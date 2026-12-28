# Koï

Un menu pour tes jeux Switch sur Mac, fait pour la télé et la manette. **[Le site](https://thomashbrnrd.github.io/koi/)** le montre, à essayer.

Koï présente tes jeux, les installe, puis les lance dans sa fenêtre avec son propre moteur. Ce n'est pas un émulateur : le code du jeu tourne directement sur ton Mac.

## Construire depuis les sources

Avec les outils en ligne de commande de Xcode, CMake, Ninja et [micromamba](https://mamba.readthedocs.io/en/latest/installation/micromamba-installation.html), sur macOS 15 :

```sh
micromamba create -y -p engine/build/env -f engine/environment.yml   # une seule fois
app/build.sh
open build/Koi.app
```

## Contribuer

1. Active la vérification des messages de commit : `git config core.hooksPath tools/hooks`.
2. Mets le code en forme avec `app/check.sh --fix` (il faut Node.js).
3. Écris des [commits conventionnels](https://www.conventionalcommits.org), en français, avec leur [gitmoji](https://gitmoji.dev). Sur `main`, un `feat`, un `fix` ou un `perf` publie une version, et son texte devient la note de version : écris ce que le joueur remarquera.

Rien ne doit venir d'un jeu dans le dépôt : ni jeu, ni clé, ni pochette.

## Mentions

[Licence MIT](LICENSE) pour Koï. Son moteur, dans [`engine/`](engine/README.md), est un programme à part : il vient de [nxnative](https://github.com/stonejing/nxnative) (MIT) et contient une partie d'Eden, donc ses programmes sont sous GPL-3.0. Koï ne contient aucun jeu, aucune clé et aucune pochette : il te faut tes propres copies. Projet sans lien avec Nintendo.
