# Publicar Nexus

Nexus se reparte en las releases de GitHub de `JDis03/DroidDeck`. Una versión publicada sigue esas releases: busca al abrirse
(como mucho cada 6 horas), baja la nueva por Wi-Fi, comprueba su SHA-256 y su firma, y muestra un aviso. Android siempre pide
confirmar la instalación, porque Nexus apunta a Android 9 y la instalación sin toque exige apuntar a una versión reciente.

El APK publicado se instala en Android 9 o posterior y lleva siempre el launcher Forever Plus. Las compilaciones normales (`tools/nexus.sh instalar`) no buscan
actualizaciones.

## Una sola vez: la llave

```
tools/release/make-nexus-key.sh
```

Crea la llave en `~/nexus-llave`. Copia esa carpeta a dos lugares fuera del PC: sin ella nadie recibe otra versión. No la subas
ni la mandes por chat, porque quien la tenga puede firmar versiones de Nexus. Después haz commit de `keystore/nexus-signer.sha256`,
que es solo la huella pública.

Un Nexus firmado con la llave de prueba se actualiza al publicado sin perder nada. Al revés no: desde entonces ese teléfono
rechaza la llave de prueba, y `tools/nexus.sh` firma con tu llave las compilaciones que instales en él.

## Cada versión

1. Sube el número en `tools/release/nexus-release.txt`, haz commit y súbelo a GitHub.
2. `tools/nexus.sh publicar`. Compila ese commit desde cero en una copia limpia, firma el APK y lo revisa. No sube nada.
3. Pruébalo en un teléfono.
4. Ejecuta el comando `gh release create` que muestra al final. Eso lo publica.

`publicar` se detiene si falta la llave o el launcher, si hay cambios sin subir, si la versión ya existe, si el launcher trae una
llave o datos personales, o si algo que Nexus descarga ya no está publicado. `tools/nexus.sh launcher` hace solo la revisión del
launcher.

La última release del repositorio tiene que ser siempre la de la app. Publica cualquier otra (gamescope, por ejemplo) con
`--latest=false`, o Nexus no encontrará su versión.

## Lo que ve alguien con un teléfono sin Nexus

1. Android pide permiso para instalar apps desde el navegador, y Play Protect puede avisar.
2. Nexus baja solo su Linux (unos 290 MB) y Proton (unos 640 MB) si hay Wi-Fi y el ahorro de batería está apagado. Si no, espera
   a que toque el botón.
3. En "WoW Forever+", el launcher ofrece instalar el juego (unos 430 MB al empezar). Hace falta una cuenta de Forever Plus.
4. Battle.net y WoW Forever+ usan Proton 11-19.12. En Battle.net, la persona puede elegir otro en Nexus. Quien ya tenía Battle.net
   con el 11-11 pasa solo al 11-19.12 en cuanto está descargado, y eso cambia el formato de sus archivos: si después elige el
   11-11, Nexus le avisa que quizá no abra.
5. La primera actualización pide permiso para que Nexus instale apps. Después basta un toque por versión.

Si GitHub no responde, Nexus baja los archivos de DroidDeck de su copia oficial en GitLab y comprueba su huella. `publicar`
revisa lo mismo antes de compilar.

## Licencias

- Nexus, DroidDeck y MaliBridge son GPL-3.0. Cada APK lleva la licencia, y Configuración > Acerca de enlaza el código exacto de esa
  versión. Por eso solo se publica un commit que ya está en GitHub.
- MaliBridge exige conservar "MaliBridge by ASEbrahim" con su enlace, y no deja usar su nombre para promocionar una versión
  modificada.
- El launcher es un programa aparte y cerrado. Nexus lo abre como un proceso propio, y la GPL permite repartir juntos programas
  independientes (sección 5, "aggregate"). `docs/third-party/foreverplus/NOTICE` lo aclara dentro del APK. Esta es una lectura
  de la licencia, no una opinión legal.

## Verificación de desarrolladores de Google

Google extiende a todo el mundo desde 2027 la exigencia de que las apps instaladas en teléfonos certificados sean de un
desarrollador verificado, también fuera de Play. Se registran el nombre del paquete y la huella de la llave, así que las dos cosas
deben quedar decididas antes de la primera versión pública. La cuenta gratuita sirve para hasta 50 teléfonos y solo acepta
paquetes que Android no haya visto antes; la completa cuesta 25 dólares y pide identificación.
Detalles: https://developer.android.com/developer-verification
