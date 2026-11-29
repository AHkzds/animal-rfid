# Animal RFID : Flipper Zero → smartphone → I-CAD

Le Flipper lit la puce d'un animal (FDX-B, ISO 11784/11785, 134,2 kHz). Il affiche le numéro à 15 chiffres, puis émule un tag NFC. Quand vous posez le téléphone Android dessus, la page relais GitHub Pages s'ouvre. Elle copie le numéro et ouvre le formulaire I-CAD « Déclarer un animal trouvé ». Il ne vous reste qu'à coller le numéro et à saisir le captcha.

```
Animals RFID/
├── flipper_app/          ← application Flipper (.fap)
│   ├── application.fam
│   ├── animal_rfid.c     ← constante RELAY_BASE_URL tout en haut
│   └── animal_rfid.png   ← icône 10x10 (patte)
├── docs/
│   └── index.html        ← page relais (servie par GitHub Pages depuis /docs)
└── README.md
```

## Pré-remplissage I-CAD par l'URL : vérifié, impossible

Vérification faite le 29/11/2026 sur `https://www.i-cad.fr/animal_trouve` :

- Le formulaire est en **POST**, avec les champs `animal_found[id]` et `animal_found[espece]` (1 = Chien, 2 = Chat, 3 = Furet).
- Il contient un jeton CSRF `animal_found[_token]` et un **captcha image** `animal_found[captcha]`.
- Aucun paramètre GET ne pré-remplit le champ. Ont été testés `?animal_found[id]=…`, `?id=`, `?identifiant=`, `?numero=`, `?puce=` et `?search=`.

Le tag NFC pointe donc toujours vers la page relais.

---

## 1. Créer le dépôt GitHub et activer GitHub Pages

Faites-le **avant** de compiler, pour connaître l'URL finale.

1. Sur https://github.com/new :
   - **Repository name** : par exemple `animal-rfid`.
   - **Public**. GitHub Pages gratuit exige un dépôt public. La page ne contient aucune donnée : le numéro n'existe que dans l'URL du tag.
   - Ne cochez rien d'autre (pas de README), puis cliquez **Create repository**.
2. Poussez le projet depuis PowerShell, dans le dossier `Animals RFID`. Remplacez `MON_PSEUDO` :

```powershell
git init -b main
```
```powershell
git add README.md docs flipper_app/application.fam flipper_app/animal_rfid.c flipper_app/animal_rfid.png
```
```powershell
git commit -m "Animal RFID: app Flipper + page relais"
```
```powershell
git remote add origin https://github.com/MON_PSEUDO/animal-rfid.git
```
```powershell
git push -u origin main
```

   Au premier `push`, Git ouvre une fenêtre de connexion GitHub : connectez-vous dans le navigateur.

3. Activez Pages : dans le dépôt, allez dans **Settings → Pages**.
   - **Source** : `Deploy from a branch`.
   - **Branch** : `main`, dossier **`/docs`**, puis **Save**.
   - Attendez 1 à 2 minutes et rechargez la page. Le message « Your site is live at **https://MON_PSEUDO.github.io/animal-rfid/** » apparaît.
   - Vérifiez que **Enforce HTTPS** est coché. C'est le cas par défaut pour `*.github.io`. HTTPS est indispensable pour `navigator.clipboard`.
4. Testez dans le navigateur du téléphone :
   `https://MON_PSEUDO.github.io/animal-rfid/?chip=250269812345678&site=icad`

> Variante sans dossier `docs/` : vous pouvez créer un dépôt qui ne contient que `index.html` à la racine. Choisissez alors la branche `main`, dossier `/ (root)`.

## 2. Renseigner l'URL dans l'app Flipper

En haut de `flipper_app/animal_rfid.c` :

```c
#define RELAY_BASE_URL "https://MON_PSEUDO.github.io/animal-rfid/"
```

Gardez le `/` final. Le Flipper ajoute `?chip=<15 chiffres>&site=icad`.

## 3. Compiler le `.fap` avec ufbt

ufbt est déjà installé sur ce PC, avec le SDK **Momentum `mntm-012`** (API 87.1). Le SDK doit correspondre au firmware de votre Flipper :

```powershell
python -m pip install --upgrade ufbt
```

Firmware **Momentum** (SDK actuellement installé) :
```powershell
ufbt update --index-url=https://up.momentum-fw.dev/firmware/directory.json --channel=release
```

Firmware **officiel** (OFW) :
```powershell
ufbt update --channel=release
```

Compilation, à lancer dans le dossier de l'app :
```powershell
cd "$env:USERPROFILE\Desktop\Animals RFID\flipper_app"
```
```powershell
ufbt
```

Le fichier produit est `flipper_app\dist\animal_rfid.fap`.

Installation :
- **Flipper branché en USB** (qFlipper fermé) : la commande suivante compile, copie et lance l'app.
  ```powershell
  ufbt launch
  ```
- **À la main** : copiez `animal_rfid.fap` dans `SD:/apps/RFID/` avec qFlipper. L'app apparaît ensuite dans **Apps → RFID → Animal RFID**.

## 4. Utilisation

1. Lancez **Animal RFID**. Le menu ne contient que **Site** (I-CAD), **>> Lire la puce <<** et **>> Signal enregistre <<**.
2. Sélectionnez **>> Lire la puce <<** (OK). La LED clignote en cyan, et une animation alterne un chat qui balance la tête (« Miaou! ») et un chien qui hoche la tête en haletant (« Wouf! »), pendant que des empreintes défilent en bas de l'écran. L'animation tourne à environ 7 images par seconde, pour rester fluide sans gêner la lecture.
3. Plaquez le **dos du Flipper** contre la puce : sur le côté gauche du cou, ou entre les épaules. Gardez-le immobile. La portée FDX-B du Flipper ne dépasse pas 1 à 3 cm.
4. Une fois la puce lue, la LED s'allume en vert et le Flipper vibre. Deux canons à confettis tirent depuis les coins du bas et une pluie de confettis tombe autour d'un encadré « TROUVE ! » avec le numéro, pendant environ 2,5 secondes (OK pour passer). L'écran de résultat affiche ensuite le numéro à 15 chiffres, et l'émulation NFC est déjà active (LED magenta).
5. Sur le téléphone (déverrouillé, NFC activé), posez le **haut du dos** du téléphone sur le Flipper. Chrome ouvre la page relais.
6. Appuyez sur **Copier le numéro et ouvrir I-CAD**. Sur la page I-CAD, collez le numéro dans *Identifiant*, choisissez l'espèce, recopiez le captcha et validez.
7. Sur le Flipper : **Relire** (bouton droit) lit une autre puce, **Menu** (bouton gauche) ou Retour revient au menu.

### À partir d'un signal déjà enregistré

Le menu **>> Signal enregistre <<** ouvre le navigateur de fichiers sur `SD:/lfrfid/`. Ce dossier contient les fichiers `.rfid` sauvés par l'app native **125 kHz RFID** (Read → Save). Choisissez un fichier : l'app décode le numéro, l'affiche et lance directement l'émulation NFC, sans relire l'animal. En haut de l'écran, le nom du fichier remplace celui du registre.

- **Autre** (bouton droit) rouvre le navigateur sur le dernier dossier utilisé.
- Seuls les fichiers de protocole **FDX-B** donnent un numéro. Un badge EM4100, par exemple, affiche « Puce non animale ».

L'app écrit aussi le tag dans `SD:/apps_data/animal_rfid/relay_tag.nfc`. Vous pouvez donc le ré-émuler plus tard depuis l'app **NFC** native (Saved → relay_tag).

## Ajouter un registre

- **Flipper** : ajoutez une ligne à `registry_list[]` dans `animal_rfid.c`. Le `code` devient le paramètre `site=`.
- **Page web** : ajoutez une entrée avec le même `code` dans `REGISTRIES` de `docs/index.html` (nom, URL de la page de recherche).

## Notes techniques

- Lecture : `LFRFIDWorker` en mode `LFRFIDWorkerReadTypeAuto`. Seul le protocole `LFRFIDProtocolFDXB` donne un numéro. Toute autre puce LF (badge EM4100, etc.) affiche « Puce non animale ».
- Numéro : code pays sur 10 bits et code national sur 38 bits, formatés en `%03u%012llu` (15 chiffres), comme l'app RFID native.
- NFC : NTAG215 (Type 2). La mémoire contient un message NDEF avec un seul enregistrement URI (préfixe `0x04` = `https://`). L'UID est aléatoire, en 7 octets `04 xx…`. L'émulation passe par `nfc_listener` avec `NfcProtocolMfUltralight`.
- Page relais : une copie silencieuse est tentée au chargement, mais Chrome Android la refuse en général sans geste de l'utilisateur. Le gros bouton appelle `navigator.clipboard.writeText()` pendant le geste, avec repli sur `execCommand('copy')`. Il ouvre ensuite `https://www.i-cad.fr/animal_trouve` dans le même onglet.
