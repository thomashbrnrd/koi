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

Koï installe chaque jeu une fois, avant la première partie : compte de 5 à 10 minutes. Il te faut :

- un Mac à puce Apple, avec **macOS 15** ou plus récent ;
- **de la place** : environ deux fois la taille du jeu, plus 5 Go.

Le bouton Home de la manette te ramène à Koï, et le jeu t’attend en pause. De là, tu peux le reprendre ou le fermer.

Koï est surtout essayé avec **Mario Kart 8 Deluxe**, seul ou à quatre. Beaucoup d’autres jeux ne marchent pas encore.

## Un jeu n’apparaît pas

- **Le format** : Koï lit les fichiers .nsp. Les .xci et les .nsz viendront plus tard.
- **Les clés** : Koï a besoin du fichier `prod.keys` de ta console. Il le cherche dans le dossier de tes jeux, puis dans ceux de Ryujinx et d’Eden. Si un jeu récent manque, tes clés sont peut-être plus anciennes que lui.

## Tout effacer

Quitte Koï, mets l’app à la corbeille, puis le dossier `Bibliothèque/Application Support/Koi` de ton compte, qui contient les jeux installés **et tes sauvegardes**. Tes fichiers de jeux ne sont pas touchés.
