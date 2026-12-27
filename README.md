# Koï

Un menu pour tes jeux Switch sur Mac, fait pour la télé et la manette. **[Le site](https://thomashbrnrd.github.io/koi/)** le montre, à essayer.

Koï présente tes jeux, avec leurs pochettes. Il ne les lance pas encore.

## Construire depuis les sources

Avec les outils en ligne de commande de Xcode, sur macOS 15 :

```sh
app/build.sh
open build/Koi.app
```

## Contribuer

1. Active la vérification des messages de commit : `git config core.hooksPath tools/hooks`.
2. Mets le code en forme avec `app/check.sh --fix` (il faut Node.js).
3. Écris des [commits conventionnels](https://www.conventionalcommits.org), en français, avec leur [gitmoji](https://gitmoji.dev). Sur `main`, un `feat`, un `fix` ou un `perf` publie une version, et son texte devient la note de version : écris ce que le joueur remarquera.

Rien ne doit venir d'un jeu dans le dépôt : ni jeu, ni clé, ni pochette.

## Mentions

[Licence MIT](LICENSE). Koï ne contient aucun jeu, aucune clé et aucune pochette : il te faut tes propres copies. Projet sans lien avec Nintendo.
