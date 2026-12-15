## Compilar y ejecutar

Requiere `g++` con C++23, Make y pthread. La GUI requiere Qt 6 o Qt 5 Widgets y
`pkg-config`.

```sh
make
./build/simulator
```

- `make` o `make GUI=auto` habilita la GUI si detecta Qt Widgets.
- `make GUI=1` exige Qt Widgets.
- `make GUI=0` compila solo la consola.

El simulador inicia pausado, con Round Robin (quantum 2), reemplazo FIFO y
1000 ms/tick. La RAM simulada tiene 64 KB, distribuidos en ocho marcos de 8 KB,
con una cuota máxima de tres marcos por proceso. Usa paginación bajo demanda y
reemplazo local FIFO o LRU. Al finalizar un proceso se liberan sus marcos.

## Comandos

| Comando | Función |
|---|---|
| `create <nombre> <burst> <tam_kb> [prioridad]` | Crea un proceso con nombre sin espacios, ráfaga y tamaño en KB enteros positivos, y prioridad 1–5 (defecto 3). |
| `load <archivo>` | Valida y carga el lote CSV completo. Un error rechaza todo el lote sin consumir PID. |
| `ps` / `pcb <PID>` | Lista procesos o muestra su PCB. El PID debe ser un entero positivo existente. |
| `set_sched RR [quantum]` / `set_sched SRTF` | Cambia el planificador. RR admite quantum entero positivo (defecto 2). |
| `set_repl FIFO` / `set_repl LRU` | Cambia la política de reemplazo. Solo admite los identificadores exactos `FIFO` y `LRU`. |
| `set_speed <ms>` | Retardo entero por tick entre 50 y 5000 ms. |
| `start` / `pause` | Reanuda o congela el reloj. |
| `mem` | Muestra los marcos libres u ocupados, el PID y la página residente, la política, la cuota y la ocupación de RAM. |
| `pagetable <PID>` | Muestra la tabla de páginas, el bit de presencia, los ticks de carga y último acceso y la secuencia de referencias. El PID debe ser un entero positivo existente. |
| `pagefaults` | Muestra la traza de aciertos, fallos y reemplazos, con marco, víctima y política cuando corresponde, y sus totales y porcentajes. |
| `gantt` / `stats` | Muestra el historial de CPU o las métricas de planificación. |
| `gui` | Abre o vuelve a mostrar el monitor. |
| `help` / `exit` | Muestra la ayuda o cierra la simulación. EOF también cierra. |

`mem` y `pagefaults` no admiten argumentos. El historial de memoria sigue
disponible al finalizar los procesos.

## Escenarios oficiales

FIFO/RR

```text
set_sched RR 2
set_repl FIFO
create Proc_A 5 32 1
create Proc_B 3 16 2
start
```

LRU/SRTF, desde una sesión nueva

```text
set_sched SRTF
set_repl LRU
load tests/prueba_mem.txt
start
```

El [lote oficial](tests/prueba_mem.txt) usa el formato
`NOMBRE,BURST_TIME,PRIORIDAD,ARRIVAL_TIME,TAM_KB`. Se requieren cinco campos por
fila. Se omiten las líneas vacías y los comentarios con `#` al inicio, y se
recortan los espacios alrededor de cada campo. Se validan el nombre, la ráfaga,
la prioridad y el tamaño con las mismas reglas de `create`. La llegada es un
tick absoluto entero no negativo y no puede ser anterior al reloj al confirmar
la carga. El lote se confirma únicamente si todas las filas son válidas.

Usa `mem` y `pagetable <PID>` antes de iniciar para ver el estado inicial.
Durante la ejecución, `pause` congela el estado para consultar la RAM, las tablas
y la traza con `pagefaults`. Ejecuta `gui` si quieres seguir esos cambios en
el monitor y `start` para reanudar. Al terminar, usa `mem` para comprobar la
liberación de marcos, `pagefaults` para consultar la traza y `gantt` y `stats`
para revisar la planificación. Si el motor sigue activo después, registra IDLE.
Las referencias aleatorias pueden producir distintos conteos de aciertos, fallos
y reemplazos.

## GUI

Muestra procesos, tiempos del PCB, política de planificación, reloj, pausa,
velocidad, métricas y Gantt. La sección de memoria muestra los ocho marcos,
el PID y la página residente con el mismo color del Gantt, la política activa,
la cuota, la ocupación de RAM y los ocho reemplazos más recientes. Se
actualiza cada 100 ms.

La consola sigue operativa. Cerrar la ventana mantiene la simulación y `gui`
la reabre. `exit` cierra ambos.

## Modelo y estructura

`src/model.*` contiene PCB y planificación, `src/runtime.*` el motor y la
sincronización, `src/cli.*` los comandos, `src/gui.*` el monitor y su comunicación,
y `src/main.cpp` el arranque y cierre. `src/mmu.hpp` y `src/mmu.cpp` definen la RAM,
las tablas de páginas, los accesos y el reemplazo. `tests/` contiene las pruebas
y las cargas por lotes.

[Informe técnico de Fase II](docs/Informe%20Proyecto%20Fase%20II.pdf)

## Pruebas

```sh
make test       # CPU, MMU, FIFO/LRU, saturación, CLI, batch y concurrencia
make sanitize   # Suite C++ con AddressSanitizer y UndefinedBehaviorSanitizer
make gui-test   # RAM y reemplazos en Qt offscreen, reapertura y regresiones
```

`make gui-test` requiere Qt Widgets y guarda `build/gui-preview.png`. Las suites
también comprueban que la CLI y el motor siguen disponibles ante un fallo de Qt.

<details>
  <summary>meow</summary>
  <img src="https://imgs.search.brave.com/ceR2BWyrbgfQnTIT_Hu5hFiiDICWfw4-ckawuJml1aU/rs:fit:860:0:0:0/g:ce/aHR0cHM6Ly9wcmV2/aWV3LnJlZGQuaXQv/aW0tYmVpbmctaG9w/ZWZ1bC1oZXJlLWlz/LXRoaXMtYWktc25v/dy1sZW9wYXJkLXBo/b3RvLXNhdy1pdC12/MC1wNGt3bmRmMTJw/eWgxLnBuZz93aWR0/aD05NTkmZm9ybWF0/PXBuZyZhdXRvPXdl/YnAmcz04MjQyZDY4/OWFhNTA4ZmFjY2Rh/YzZlYzEwMjQwY2Fl/YzAxNTZlZmJm" width="100%" alt="meow">
</details>
