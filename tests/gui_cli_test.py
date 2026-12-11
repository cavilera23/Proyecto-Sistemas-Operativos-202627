import os
import subprocess
import sys
import time

binary = sys.argv[1]
environment = dict(os.environ, QT_QPA_PLATFORM="offscreen")
for finish in ("exit\n", ""):
    process = subprocess.Popen([binary], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                               stderr=subprocess.PIPE, text=True, env=environment)
    try:
        process.stdin.write("gui extra\ncreate A 40 8\nmem\nset_speed 50\ngui\nstart\n")
        process.stdin.flush()
        time.sleep(0.25)  # Keep stdin open while Qt initializes and processes events.
        assert process.poll() is None, "GUI termino la CLI prematuramente"
        output, errors = process.communicate("pause\nset_repl LRU\ngui\nmem\npagetable 1\nps\n" + finish, timeout=5)
        assert process.returncode == 0, (output, errors)
        assert output.count("Apertura del monitor grafico solicitada.") == 2, output
        assert output.count("[ERROR") == 1 and "ERROR GUI" not in errors, (output, errors)
        assert "BURST RESTANTE" in output, output
        assert "Politica de Reemplazo: FIFO" in output and "0 / 8 (0.00%)" in output, output
        assert "Politica de Reemplazo: LRU" in output and "1 / 8 (12.50%)" in output, output
        assert "Marco 0 : [PID 1 - Pag 0]" in output, output
    finally:
        if process.poll() is None:
            process.kill()
            process.wait()

environment = {k: v for k, v in os.environ.items()
               if k not in ("DISPLAY", "WAYLAND_DISPLAY", "QT_QPA_PLATFORM")}
result = subprocess.run([binary], input="gui\ncreate Sigue 1 8\nexit\n", env=environment,
                        text=True, capture_output=True, timeout=3)
assert result.returncode == 0 and "[ERROR" in result.stdout and "PID: 1" in result.stdout, result
print("OK: gui desde CLI, solicitudes repetidas, exit, EOF y ausencia de sesion grafica")

environment = dict(os.environ, QT_QPA_PLATFORM="simulator_invalid_platform")
process = subprocess.Popen([binary], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                           stderr=subprocess.PIPE, text=True, env=environment)
try:
    process.stdin.write("gui\ncreate A 20 8\nset_speed 50\nstart\n")
    process.stdin.flush()
    time.sleep(0.4)
    assert process.poll() is None, "Fallo de Qt termino la consola"
    output, errors = process.communicate("pause\ncreate Sigue 1 8\nps\nexit\n", timeout=5)
    assert process.returncode == 0, (output, errors)
    assert "PID: 2" in output and "Sigue" in output, output
    assert "[ERROR GUI]" in errors, errors
finally:
    if process.poll() is None:
        process.kill()
        process.wait()
print("OK: fallo de inicializacion Qt aislado; CLI y motor siguen disponibles")
