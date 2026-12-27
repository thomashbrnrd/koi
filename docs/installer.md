---
layout: page
title: Installer Koï
permalink: /installer.html
description: Installer Koï sur un Mac à puce Apple, et retrouver ses jeux Switch.
---
1. [Télécharge Koï](https://github.com/{{ site.repository }}/releases/latest/download/Koi-Mac.dmg), ouvre le fichier, puis glisse Koï dans **Applications**.
2. Ouvre Koï. macOS le bloque la première fois, car l’app n’est pas validée par Apple : ferme le message.
3. Va dans **Réglages Système > Confidentialité et sécurité**, descends jusqu’au message sur Koï, puis clique sur **Ouvrir quand même**.
4. Dans Koï, choisis **Ajouter des jeux**, puis le dossier où tu les ranges.

## Pour jouer

Koï prépare chaque jeu une fois, avant la première partie : compte de 5 à 30 minutes. Il te faut :

- **macOS 26.6** ou plus récent ;
- **[Xcode](https://apps.apple.com/app/xcode/id497799835) 27** ou plus récent, gratuit sur l’App Store. Ouvre-le une fois pour finir son installation, puis referme-le ;
- **de la place** : deux fois la taille du jeu, plus 10 Go, pendant la préparation.

Pour quitter un jeu, garde le bouton Home de la manette appuyé deux secondes, ou appuie sur Cmd + Q : tu reviens à Koï.

## Un jeu n’apparaît pas

- **Le format** : Koï lit les fichiers .nsp. Les .xci et les .nsz viendront plus tard.
- **Les clés** : Koï a besoin du fichier `prod.keys` de ta console. Il le cherche dans le dossier de tes jeux, puis dans ceux de Ryujinx et d’Eden. Si un jeu récent manque, tes clés sont peut-être plus anciennes que lui.

## Tout effacer

Quitte Koï, mets l’app à la corbeille, puis le dossier `Bibliothèque/Application Support/Koi` de ton compte, qui contient aussi les jeux préparés. Tes fichiers de jeux ne sont pas touchés, et tes sauvegardes restent dans `Bibliothèque/Application Support/nxnative`.
