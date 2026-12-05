# Receptor Bluetooth → USB para el Corne (nice!nano extra + MSP1503)

El receptor va conectado por cable a la computadora. Recibe el Corne por
Bluetooth y lo presenta como un **teclado USB normal**, sin drivers. Es
**opcional**: el Corne sigue con sus 5 perfiles Bluetooth y el receptor
ocupa uno de ellos, igual que un celular o una laptop.

El firmware es [HID Remapper](https://github.com/jfedor2/hid-remapper)
(jfedor2, licencia MIT), versión Bluetooth para nice!nano. Le agregamos la
pantalla MSP1503 con una animación de **radar**:

- Un barrido gira sobre tres anillos.
- Las dos mitades del Corne son dos señales: **L** y **R**. Mientras más
  lejos del centro está una señal, más batería tiene esa mitad. Al lado de
  cada señal aparece el porcentaje.
- Abajo aparece "EMPAREJANDO" o "SIN TECLADO" cuando corresponde.
- La pantalla se apaga si no hay teclado o si no escribes en 5 minutos.

Las baterías salen del anuncio que ya emite la mitad izquierda
(`CONFIG_ZMK_STATUS_ADVERTISEMENT`).

## Conexiones (nice!nano v2)

| nice!nano v2 | MSP1503 / otro |
|---|---|
| VCC (3.3 V) | VCC de la pantalla |
| GND | GND de la pantalla |
| D4 / P0.22 | SDA |
| D5 / P0.24 | SCL |
| D2 / P0.17 | Botón opcional a GND: emparejar (mantener 3 s = olvidar teclados) |
| D3 / P0.20 | LED opcional de actividad (con resistencia a GND) |

D2 y D3 son los que HID Remapper ya usa para su botón y su LED, por eso la
pantalla va en D4/D5 (no en D2/D3 como la versión "solo pantalla").

## Instalar

1. Descarga `corne_receiver_nice_nano.uf2` desde el artefacto
   **corne_receiver** de la acción "Build receiver" en GitHub.
2. Conecta el nice!nano por USB y presiona reset dos veces rápido. Aparece
   una unidad USB.
3. Copia el `.uf2` a esa unidad.

## Emparejar el Corne

1. En el Corne, ve a la capa FUNCTIONS y elige un perfil BT libre. Si ya
   estaba usado, borra ese perfil con `BT_CLR`.
2. La primera vez, el receptor entra solo en modo emparejar. La pantalla dice
   "Emparejando..." y el LED azul queda fijo. Después dirá "USB <- Corne OK".
3. Listo. Para usar el receptor, cambia el Corne a ese perfil. Para volver al
   Bluetooth directo, cambia a otro perfil.

Para emparejar otro teclado o borrar los emparejados sin botón, usa
[remapper.org/config](https://www.remapper.org/config/) en Chrome. Ahí también
puedes remapear teclas si quieres.

## Compilar

`receiver/build.sh` hace lo siguiente:

1. Descarga el nRF Connect SDK v3.4.2.
2. Descarga HID Remapper en un commit fijo.
3. Le aplica `hid-remapper-screen.patch`, que agrega dos ganchos para la
   pantalla y una búsqueda pasiva cuando el teclado ya está conectado.
4. Compila con `receiver/screen/` y el driver SSD1327 de este repo.

GitHub Actions hace todo esto en `.github/workflows/receiver.yml`.
