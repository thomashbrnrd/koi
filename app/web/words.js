// The page's words: written in English in the code, and here in the other languages. {0} is a value. The language, `lang`, is in app.js.

const words = {
  fr: {
    // Settings: the first three names are also those that versions up to 0.4 kept
    Appearance: 'Apparence',
    'Menu sounds': 'Sons du menu',
    'Confirm button': 'Bouton de validation',
    'Game resolution': 'Résolution',
    Language: 'Langue',
    Automatic: 'Automatique',
    Light: 'Claire',
    Dark: 'Sombre',
    On: 'Activés',
    Off: 'Coupés',
    'The one marked A': 'Celui marqué A',
    'The bottom one': 'Celui du bas',
    'Same as the system': 'Celle du système',
    'Show FPS': 'Afficher les FPS',
    'Full screen': 'Plein écran',
    Yes: 'Oui',
    No: 'Non',
    'Game folder': 'Dossier de jeux',

    // Home
    'Player {0}': 'Joueur {0}',
    Connected: 'Connecté',
    'Add games': 'Ajouter des jeux',
    Controllers: 'Manettes',
    Settings: 'Réglages',
    'Quit Koï': 'Quitter Koï',
    'Hide Koï': 'Masquer Koï',
    'Full Screen': 'Plein écran',
    Close: 'Fermer',
    Play: 'Jouer',
    Resume: 'Reprendre',
    Install: 'Installer',
    View: 'Voir',
    Open: 'Ouvrir',
    Back: 'Retour',
    OK: 'Valider',
    'All games': 'Tous les jeux',
    'Welcome to Koï': 'Bienvenue dans Koï',
    'Choose the folder with your games to start': 'Choisis le dossier de tes jeux pour commencer',
    'No controller': 'Aucune manette',
    'No controller connected': 'Aucune manette connectée',
    'controller connected': 'manette connectée',
    'controllers connected': 'manettes connectées',
    game: 'jeu',
    games: 'jeux',
    GB: 'Go',
    'Home screen order': 'Ordre de l’accueil',
    'Sort by name': 'Trier par nom',

    // A game
    Waiting: 'En attente',
    'Installing {0}%': 'Installation {0} %',
    'Opening…': 'Ouverture…',
    Running: 'En cours',
    'The game is missing: only its update is here': 'Il manque le jeu : seule sa mise à jour est là',
    'To install before playing for the first time': 'À installer avant la première partie',
    'Koï is installing this game': 'Koï installe ce jeu',
    'The game is opening. The first time, it can take a minute.': 'Le jeu s’ouvre. La première fois, cela peut prendre une minute.',
    'Version {0}': 'Version {0}',
    'add-on': 'extension',
    'add-ons': 'extensions',
    'Last played {0}': 'Dernière partie {0}',
    'Never played': 'Jamais lancé',
    today: 'aujourd’hui',
    yesterday: 'hier',
    '4 days ago': 'il y a 4 jours',
    '2 weeks ago': 'il y a 2 semaines',
    'last month': 'le mois dernier',
    'Game options': 'Options du jeu',
    'Close the game': 'Fermer le jeu',
    'Put first on the home screen': 'Mettre en premier sur l’accueil',
    Done: 'C’est fait',
    'Remove from Koï': 'Retirer de Koï',

    // Installing
    'To update': 'À mettre à jour',
    'To update before playing': 'À mettre à jour avant de jouer',
    'An update is ready': 'Une mise à jour est prête',
    'It takes 5 to 15 minutes. Your saves stay as they are, and you can play something else in the meantime.':
      'Compte de 5 à 15 minutes. Tes sauvegardes ne changent pas, et tu peux jouer à autre chose pendant ce temps.',
    'You can play something else in the meantime. Leave Koï open.': 'Tu peux jouer à autre chose pendant ce temps. Laisse Koï ouvert.',
    'Close this game first, then update it.': 'Ferme d’abord ce jeu, puis mets-le à jour.',
    'The installation stopped': 'L’installation s’est arrêtée',
    'To install only once': 'À installer une seule fois',
    'Koï adapts the game to your computer. It takes 5 to 15 minutes; you can play something else in the meantime.':
      'Koï adapte le jeu à ton ordinateur. Compte de 5 à 15 minutes ; tu peux jouer à autre chose pendant ce temps.',
    'Try again': 'Réessayer',
    'Install the game': 'Installer le jeu',
    Later: 'Plus tard',
    'Almost ready': 'Bientôt prêt',
    'Koï is adapting the game to your computer. This is done only once, and you can play something else in the meantime. Leave Koï open.':
      'Koï adapte le jeu à ton ordinateur. C’est à faire une seule fois, et tu peux jouer à autre chose pendant ce temps. Laisse Koï ouvert.',
    'Back to my games': 'Revenir à mes jeux',
    'Koï does not run games on this system yet: only on a Mac or on Windows for now.':
      'Koï ne lance pas encore les jeux sur ce système : seulement sur Mac ou sur Windows pour le moment.',
    'There is not enough space on your computer: it takes the size of the game, plus 8 GB.':
      'Il n’y a pas assez de place sur ton ordinateur : il faut la taille du jeu, plus 8 Go.',
    'Koï could not install this game.': 'Koï n’a pas réussi à installer ce jeu.',

    // Adding games
    'Where are your games?': 'Où sont tes jeux ?',
    'Choose the folder that contains them. Koï finds the games, their updates and their add-ons, then takes care of the rest.':
      'Choisis le dossier qui les contient. Koï trouve les jeux, leurs mises à jour et leurs extensions, puis s’occupe du reste.',
    'Choose a folder': 'Choisir un dossier',
    'You also need the key file of your own console. Koï recognises it if it is in the same folder.':
      'Il te faudra aussi le fichier de clés de ta propre console. Koï le reconnaît s’il est dans le même dossier.',
    'Looking for games': 'Recherche des jeux',
    'Koï is going through the folder.': 'Koï parcourt le dossier.',
    'new game': 'nouveau jeu',
    'new games': 'nouveaux jeux',
    'Console keys found.': 'Clés de la console trouvées.',
    'unreadable file': 'fichier illisible',
    'unreadable files': 'fichiers illisibles',
    'damaged, or newer than your keys.': 'abîmé, ou plus récent que tes clés.',
    'Add them': 'Les ajouter',
    'No new games': 'Aucun nouveau jeu',
    'Your console’s keys are missing': 'Il manque les clés de ta console',
    'Koï reads .nsp, .nsz, .xci and .xcz files. Those in this folder are already on the home screen, or there are none.':
      'Koï lit les fichiers .nsp, .nsz, .xci et .xcz. Ceux de ce dossier sont déjà sur l’accueil, ou il n’y en a pas.',
    'Copy your console’s prod.keys file to the folder of your games, then choose it again.':
      'Copie le fichier prod.keys de ta console dans le dossier de tes jeux, puis choisis-le à nouveau.',
    'Back to the home screen': 'Retour à l’accueil',
    'Choose the folder that contains your games': 'Choisis le dossier qui contient tes jeux',
    Choose: 'Choisir',

    // Controllers
    Free: 'Libre',
    'You can connect up to 4.': 'Tu peux en connecter jusqu’à 4.',
    'Plug in a controller, or connect it with Bluetooth.': 'Branche une manette, ou connecte-la en Bluetooth.',
    'All set': 'C’est bon',
    'Who is playing?': 'Qui joue ?',
    'On each controller, press L and R together. The first one is player 1.':
      'Sur chaque manette, appuie sur L et R en même temps. Le premier est le joueur 1.',
    'Press L and R together on the controller you will play with.': 'Appuie sur L et R en même temps sur la manette qui joue.',
    Ready: 'Prêt',
    'more player needed': 'joueur manquant',
    'more players needed': 'joueurs manquants',

    // Updates
    'Update Koï': 'Mettre à jour',
    'Updating Koï': 'Mise à jour de Koï',
    'Koï {0} is available. It takes a minute, and your games and saves stay as they are.':
      'Koï {0} est disponible. Cela prend une minute, et tes jeux et tes sauvegardes ne changent pas.',
    Update: 'Mettre à jour',
    'Close your game first, then update Koï.': 'Ferme d’abord ton jeu, puis mets Koï à jour.',
    'Wait for the installation to end, then update Koï.': 'Attends la fin de l’installation, puis mets Koï à jour.',
    'Koï will close, then open again by itself. Your games and saves stay as they are.':
      'Koï va se fermer, puis se rouvrir tout seul. Tes jeux et tes sauvegardes ne changent pas.',
    'Downloading {0}%': 'Téléchargement {0} %',
    'Koï is about to open again': 'Koï va se rouvrir',
    'Koï could not be updated. Check your internet connection, or get the new version from its site.':
      'La mise à jour de Koï a échoué. Vérifie ta connexion à Internet, ou prends la nouvelle version sur son site.',
    'Open its site': 'Ouvrir son site',

    // The player's name
    'Your name': 'Ton prénom',
    Space: 'Espace',
    Erase: 'Effacer',
    'Games that show the name of the player will use it.': 'Les jeux qui affichent le nom du joueur l’utiliseront.',

    // Questions
    Cancel: 'Annuler',
    'Got it': 'Compris',
    'This folder only contains the update of this game. Add the game itself too.':
      'Ce dossier ne contient que la mise à jour de ce jeu. Ajoute aussi le jeu lui-même.',
    '{0} is still open. Close it to play {1}? Anything not saved will be lost.':
      '{0} est encore ouvert. Le fermer pour lancer {1} ? Ce qui n’est pas sauvegardé sera perdu.',
    'Close and play': 'Fermer et jouer',
    'Quit Koï? The installation in progress will have to be started again.': 'Quitter Koï ? L’installation en cours sera à relancer.',
    'Quit Koï?': 'Quitter Koï ?',
    Quit: 'Quitter',
    'In the app, the window would close here.': 'Dans l’app, la fenêtre se fermerait ici.',
    'Close {0}? Anything not saved will be lost.': 'Fermer {0} ? Ce qui n’est pas sauvegardé sera perdu.',
    'Remove {0} from Koï? The game’s file and your saves stay in place.':
      'Retirer {0} de Koï ? Le fichier du jeu et tes sauvegardes restent en place.',
    Remove: 'Retirer',
    'Stop using the folder {0}? Nothing is deleted.': 'Ne plus utiliser le dossier {0} ? Rien n’est effacé.',
    'Stop using it': 'Ne plus l’utiliser',
    'Mock-up, made-up games': 'Maquette, jeux fictifs',
  },
};
const t = (text, ...values) => (words[lang]?.[text] ?? text).replace(/\{(\d)\}/g, (_, i) => values[i]);
