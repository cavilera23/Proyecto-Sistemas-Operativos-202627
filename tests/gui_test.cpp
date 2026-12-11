#include "gui.hpp"

#include <QApplication>
#include <QEventLoop>
#include <QLabel>
#include <QPixmap>
#include <QTableWidget>
#include <QTimer>
#include <QWidget>
#include <chrono>
#include <iostream>
#include <stdexcept>

namespace {
void require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}
void wait_events(int milliseconds) {
    QEventLoop loop;
    QTimer::singleShot(milliseconds, &loop, &QEventLoop::quit);
    loop.exec();
}

void wait_until(const auto& ready, const char* message) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!ready()) {
        require(std::chrono::steady_clock::now() < deadline, message);
        wait_events(10);
    }
}
}

int main(int argc, char** argv) {
    qunsetenv("QT_QPA_PLATFORMTHEME");
    qputenv("QT_STYLE_OVERRIDE", "Fusion");
    QApplication app(argc, argv);
    app.setQuitOnLastWindowClosed(false);
    try {
        sim::Runtime runtime;
        runtime.launch();
        runtime.set_policy(sim::Policy::SRTF, 2);
        runtime.load({{"Job_A", 4, 2, 0, 8}, {"Job_B", 2, 1, 1, 8}, {"Job_C", 1, 3, 3, 8}});
        runtime.set_speed(80);
        auto window = sim::create_gui_window(runtime);
        window->show();
        wait_events(120);
        auto* table = window->findChild<QTableWidget*>("processes");
        auto* summary = window->findChild<QLabel*>("summary");
        auto* metrics = window->findChild<QLabel*>("metrics");
        auto* gantt = window->findChild<QWidget*>("gantt");
        require(table && summary && metrics && gantt, "Faltan componentes del monitor");
        require(table->rowCount() == 3 && table->item(1, 2)->text() == "NEW", "Llegadas futuras incorrectas");
        require(summary->text().contains("Pausado") && summary->text().contains("SRTF"), "Estado inicial incorrecto");
        require(metrics->text().contains("WT promedio: —"), "Metricas prematuras inventadas");
        auto* memory = window->findChild<QLabel*>("memorySummary");
        auto* replacements = window->findChild<QLabel*>("replacements");
        require(memory && replacements, "Falta la seccion de memoria");
        std::array<QLabel*, sim::MMU::frame_count> frames;
        for (std::size_t i = 0; i < frames.size(); ++i) {
            frames[i] = window->findChild<QLabel*>(QString("frame%1").arg(i));
            require(frames[i] && frames[i]->text() == QString("Marco %1\nFREE").arg(i) &&
                    frames[i]->palette().color(QPalette::Window) == QColor(110, 120, 135),
                    "Marco inicial incorrecto");
        }
        require(memory->text().contains("RAM: 64 KB · Marco: 8 KB · Política activa: FIFO") &&
                memory->text().contains("Cuota: 3 marcos por proceso") &&
                memory->text().contains("0 / 8 (0.00%)") &&
                replacements->text() == "Sin reemplazos todavía", "Resumen inicial de RAM incorrecto");
        require(window->grab().save("build/gui-ram-libre.png"), "No se pudo guardar RAM libre");

        runtime.start();
        wait_until([&] { return runtime.monitor_snapshot().busy_ticks > 0; }, "Motor no cargo un marco");
        runtime.pause();
        const auto paused = runtime.monitor_snapshot();
        std::size_t occupied = 0;
        for (const auto& frame : paused.frames) occupied += frame.occupant.has_value();
        require(occupied > 0, "Pausa sin marcos residentes");
        const auto occupancy = QString("%1 / 8 (%2%)").arg(occupied).arg(12.5 * occupied, 0, 'f', 2);
        wait_until([&] { return memory->text().contains(occupancy); }, "Ocupacion grafica incorrecta");
        const auto occupied_text = frames[0]->text();
        require(occupied_text == "Marco 0\nPID 1 · Pág 0" &&
                frames[0]->palette().color(QPalette::Window) == table->item(0, 0)->foreground().color(),
                "PID, pagina o color de marco incorrecto");
        runtime.set_replacement_policy(sim::ReplacementPolicy::LRU);
        wait_until([&] { return memory->text().contains("Política activa: LRU"); },
                   "El monitor no actualizo la politica");
        require(frames[0]->text() == occupied_text && memory->text().contains(occupancy) &&
                runtime.monitor_snapshot().clock == paused.clock, "La pausa altero los marcos");
        require(window->grab().save("build/gui-ram-ocupada.png"), "No se pudo guardar RAM ocupada");

        runtime.start();
        wait_until([&] { return runtime.monitor_snapshot().busy_ticks == 7; }, "Motor no termino");
        runtime.pause();
        wait_until([&] { return table->item(0, 2)->text() == "TERMINATED"; }, "Tabla no se actualizo");
        require(memory->text().contains("0 / 8 (0.00%)"), "Ocupacion final incorrecta");
        for (const auto* frame : frames) require(frame->text().endsWith("FREE"), "Marco final ocupado");
        require(window->grab().save("build/gui-ram-liberada.png"), "No se pudo guardar RAM liberada");
        require(table->item(0, 2)->text() == "TERMINATED", "Tabla no se actualizo");
        require(table->item(0, 7)->text() == "3" && table->item(0, 8)->text() == "7", "PCB grafico incorrecto");
        require(metrics->text().contains("WT promedio: 1.00") &&
                metrics->text().contains("TAT promedio: 3.33"), "Promedios graficos incorrectos");
        require(gantt->toolTip().contains("[4–7: Job_A]"), "Gantt grafico incorrecto");
        const auto frozen = summary->text();
        wait_events(150);
        require(summary->text() == frozen, "Pausa no congelo el monitor");
        window->close();
        require(!window->isVisible(), "Ventana no cerro");
        runtime.create("Nuevo_desde_CLI", 2, 8, 3);
        window->show();
        wait_events(150);
        require(window->isVisible() && table->rowCount() == 4, "Reapertura no actualizo la tabla");
        require(window->grab().save("build/gui-preview.png"), "No se pudo guardar vista de prueba");

        sim::MonitorSnapshot controlled;
        sim::MMU mmu;
        const std::array<std::size_t, 11> pages{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
        mmu.register_process(1, 88, pages.size(), pages);
        for (std::size_t i = 0; i < pages.size(); ++i) {
            const auto tick = static_cast<sim::Tick>(i + 1);
            const auto access = mmu.access(1, i, tick);
            if (access.victim_page)
                controlled.replacements.push_back({tick, 1, access, mmu.replacement_policy()});
        }
        controlled.frames = mmu.frames();
        auto replacement_window = sim::create_gui_window([&] { return controlled; });
        replacement_window->show();
        auto* events = replacement_window->findChild<QLabel*>("replacements");
        auto* replacement_memory = replacement_window->findChild<QLabel*>("memorySummary");
        require(events && replacement_memory, "Falta la traza de reemplazos");
        const auto trace = events->text();
        require(trace.count('\n') == 7 &&
                trace.startsWith("Tick 4 · PID 1 · Pág 0 → 3 · Marco 0 · FIFO") &&
                trace.endsWith("Tick 11 · PID 1 · Pág 7 → 10 · Marco 1 · FIFO"),
                "Traza incorrecta o desordenada");
        mmu.release_frames(1);
        controlled.frames = mmu.frames();
        controlled.replacement_policy = sim::ReplacementPolicy::LRU;
        wait_until([&] { return replacement_memory->text().contains("Política activa: LRU"); },
                   "No se actualizo la politica activa");
        require(replacement_memory->text().contains("0 / 8 (0.00%)") && events->text() == trace,
                "La liberacion o el cambio de politica altero el historial");
        runtime.shutdown();
        runtime.join();
        require(runtime.error().empty(), "Error del motor");
        std::cout << "OK: monitor, PCB, metricas, Gantt, marcos, reemplazos, pausa y reapertura\n";
    } catch (const std::exception& ex) {
        std::cerr << "FALLO GUI: " << ex.what() << '\n';
        return 1;
    }
}
