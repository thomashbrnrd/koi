# Koï

Un menu pour tes jeux Switch sur Mac, fait pour la télé et la manette. **[Le site](https://thomashbrnrd.github.io/koi/)** le montre, à essayer.

Koï présente tes jeux, les prépare avec [nxnative](https://github.com/seedds/nxnative), puis les lance en plein écran. Ce n'est pas un émulateur : chaque jeu devient une app Mac.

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

[Licence MIT](LICENSE). Koï ne contient aucun jeu, aucune clé et aucune pochette : il te faut tes propres copies. Les jeux tournent grâce à [nxnative](https://github.com/seedds/nxnative) (licence MIT), que Koï télécharge à la première préparation. Projet sans lien avec Nintendo.
