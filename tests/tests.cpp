#include "cli.hpp"
#include "mmu.hpp"

#include <chrono>
#include <iostream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {
void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

std::vector<int> execution(const sim::Model& model) {
    std::vector<int> result;
    for (const auto& segment : model.history())
        for (auto tick = segment.begin; tick < segment.end; ++tick) result.push_back(segment.pid);
    return result;
}

void invariant(const sim::Model& model) {
    int running = 0;
    sim::Tick consumed = 0;
    for (const auto& [pid, pcb] : model.processes()) {
        require(pid == pcb.pid && pcb.remaining >= 0 && pcb.remaining <= pcb.burst, "PCB corrupto");
        running += pcb.state == sim::State::Running;
        consumed += pcb.burst - pcb.remaining;
        require((pcb.state == sim::State::Terminated) == (pcb.remaining == 0), "Finalizacion invalida");
        if (pcb.completion) {
            require(pcb.first_run.has_value(), "Finalizado sin primera ejecucion");
            require(*pcb.completion - pcb.arrival == pcb.waiting + pcb.burst, "WT/TAT incorrectos");
        }
    }
    require(running <= 1, "Dos procesos ejecutando a la vez");
    require(consumed == model.busy_ticks(), "Tiempo CPU inconsistente");
}

void mmu_registration() {
    sim::MMU mmu;
    require(sim::MMU::ram_kb == 64 && sim::MMU::page_kb == 8 &&
            mmu.frames().size() == 8 && sim::MMU::max_frames_per_process == 3,
            "Geometria de RAM incorrecta");
    for (const auto& frame : mmu.frames())
        require(!frame.occupant, "Marco ocupado al iniciar");

    const std::array<std::int64_t, 6> sizes{1, 8, 9, 32, 64, 65};
    const std::array<std::size_t, 6> page_counts{1, 1, 2, 4, 8, 9};
    for (std::size_t i = 0; i < sizes.size(); ++i) {
        const int pid = static_cast<int>(i) + 1;
        mmu.register_process(pid, sizes[i], 5);
        const auto* table = mmu.page_table(pid);
        require(table && table->size_kb == sizes[i] && table->pages.size() == page_counts[i],
                "Redondeo de paginas incorrecto");
        require(table->references.size() == 5, "Longitud de referencias incorrecta");
        for (auto page : table->references)
            require(page < table->pages.size(), "Referencia fuera de rango");
        for (const auto& entry : table->pages)
            require(!entry.present() && !entry.load_tick && !entry.last_access_tick,
                    "Pagina presente o con ticks al registrar");
    }

    const std::vector<std::size_t> references{0, 1, 2, 0, 3};
    mmu.register_process(7, 32, 5, references);
    require(mmu.page_table(7) && mmu.page_table(7)->references == references,
            "No se conservo la secuencia controlada");

    const auto rejects = [&](int pid, auto size_kb, auto burst,
                             std::optional<std::span<const std::size_t>> sequence = std::nullopt) {
        try {
            mmu.register_process(pid, size_kb, burst, sequence);
            require(false, "Registro de memoria invalido aceptado");
        } catch (const std::invalid_argument&) {
        } catch (const std::length_error&) {
        }
    };
    rejects(0, 8, 5);
    rejects(8, 0, 5);
    rejects(8, 8, -1);
    rejects(7, 8, 1);
    rejects(8, 32, 4, references);
    rejects(8, 24, 5, references);
    rejects(8, 32, 5, std::span<const std::size_t>{});
    rejects(8, std::numeric_limits<std::int64_t>::max(), 1);
    rejects(8, 8, std::numeric_limits<std::int64_t>::max());
    require(!mmu.page_table(0) && !mmu.page_table(8), "El registro invalido dejo una tabla");
    require(mmu.page_table(7)->references == references, "El PID duplicado altero la tabla");
    for (const auto& frame : mmu.frames())
        require(!frame.occupant, "El registro asigno un marco");
}

void check_mmu_mappings(const sim::MMU& mmu, int pid) {
    const auto& pages = mmu.page_table(pid)->pages;
    std::size_t residents = 0;
    for (std::size_t page = 0; page < pages.size(); ++page) {
        const auto& entry = pages[page];
        if (entry.present()) {
            const auto& occupant = mmu.frames().at(*entry.frame).occupant;
            require(occupant && occupant->pid == pid && occupant->page == page,
                    "Tabla incongruente con la RAM");
            require(entry.load_tick && entry.last_access_tick, "Pagina residente sin ticks");
            ++residents;
        } else {
            require(!entry.load_tick && !entry.last_access_tick, "Pagina ausente con ticks");
        }
    }
    std::size_t owned = 0;
    for (const auto& frame : mmu.frames())
        if (frame.occupant && frame.occupant->pid == pid) ++owned;
    require(residents == owned && residents <= sim::MMU::max_frames_per_process,
            "Marcos sin mapear o cuota superada");
}

void mmu_replacement(sim::ReplacementPolicy initial, sim::ReplacementPolicy final,
                     std::size_t expected_victim, bool tied_ticks = false) {
    using sim::AccessOutcome;
    using sim::ReplacementPolicy;
    sim::MMU mmu;
    require(mmu.replacement_policy() == ReplacementPolicy::FIFO, "Politica inicial incorrecta");
    mmu.set_replacement_policy(initial);
    mmu.register_process(1, 32, 5, std::array<std::size_t, 5>{0, 1, 2, 0, 3});

    int hits = 0, faults = 0, replacements = 0;
    for (std::int64_t index = 0; index < 5; ++index) {
        if (index == 4) mmu.set_replacement_policy(final);
        const auto result = mmu.access(1, index, tied_ticks ? 0 : index);
        const auto& entry = mmu.page_table(1)->pages[result.page];
        hits += result.outcome == AccessOutcome::Hit;
        faults += result.outcome == AccessOutcome::Fault;
        replacements += result.victim_page.has_value();
        if (index < 3) {
            require(result.outcome == AccessOutcome::Fault && result.page == static_cast<std::size_t>(index) &&
                    result.frame == result.page && !result.victim_page, "Primer marco FREE incorrecto");
            const auto tick = tied_ticks ? 0 : index;
            require(entry.load_tick == tick && entry.last_access_tick == tick, "Ticks de carga incorrectos");
        } else if (index == 3) {
            require(result.outcome == AccessOutcome::Hit && result.page == 0 && result.frame == 0 &&
                    !result.victim_page, "Hit incorrecto");
            require(entry.load_tick == 0 && entry.last_access_tick == (tied_ticks ? 0 : 3),
                    "El hit no conservo la carga o actualizo el ultimo acceso");
        } else {
            require(result.outcome == AccessOutcome::Fault && result.page == 3 &&
                    result.victim_page == expected_victim && result.frame == expected_victim,
                    "Victima o marco reutilizado incorrecto");
            require(!mmu.page_table(1)->pages[expected_victim].present(), "Victima aun presente");
            const auto tick = tied_ticks ? 0 : index;
            require(entry.load_tick == tick && entry.last_access_tick == tick,
                    "Ticks de reemplazo incorrectos");
        }
        check_mmu_mappings(mmu, 1);
    }
    require(mmu.replacement_policy() == final, "Cambio de politica incorrecto");
    require(hits == 1 && faults == 4 && replacements == 1, "Totales de prueba incorrectos");
    require(!mmu.frames()[3].occupant, "La cuota no se aplico cuando habia marcos libres");
}

void mmu_saturation(std::int64_t own_frames) {
    using sim::AccessOutcome;
    sim::MMU mmu;
    const std::array<std::size_t, 3> pages{0, 1, 2};
    mmu.register_process(1, 24, 3, pages);
    mmu.register_process(2, 24, 3, pages);
    mmu.register_process(3, 24, 3, pages);
    mmu.register_process(4, 16, 2, std::array<std::size_t, 2>{0, 1});
    mmu.register_process(5, 8, 1, std::array<std::size_t, 1>{0});

    std::int64_t tick = 0;
    for (int pid : {1, 2})
        for (std::int64_t index = 0; index < 3; ++index) mmu.access(pid, index, tick++);
    for (std::int64_t index = 0; index < own_frames; ++index) mmu.access(3, index, tick++);
    for (std::int64_t index = 0; index < 2 - own_frames; ++index) mmu.access(4, index, tick++);

    const auto before = mmu.frames();
    for (const auto& frame : before) require(frame.occupant.has_value(), "La RAM no se lleno");
    for (int attempt = 0; attempt < 2; ++attempt) {
        const auto deferred = mmu.access(5, 0, tick++);
        require(deferred.outcome == AccessOutcome::Deferred && deferred.page == 0 &&
                !deferred.frame && !deferred.victim_page, "Acceso sin marcos propios no aplazado");
    }
    for (std::size_t index = 0; index < before.size(); ++index) {
        const auto& occupant = mmu.frames()[index].occupant;
        require(occupant && occupant->pid == before[index].occupant->pid &&
                occupant->page == before[index].occupant->page, "El aplazamiento altero la RAM");
    }
    require(!mmu.page_table(5)->pages[0].present(), "El aplazamiento cargo una pagina");

    const auto result = mmu.access(3, own_frames, tick);
    require(result.outcome == AccessOutcome::Fault && result.victim_page == 0 && result.frame == 6,
            "Reemplazo anticipado incorrecto");
    for (std::size_t index = 0; index < before.size(); ++index) {
        const auto& occupant = mmu.frames()[index].occupant;
        const auto expected = index == 6 ? result.page : before[index].occupant->page;
        require(occupant && occupant->pid == before[index].occupant->pid &&
                occupant->page == expected, "El reemplazo no fue local");
    }
    for (int pid = 1; pid <= 5; ++pid) check_mmu_mappings(mmu, pid);
}

void mmu_invalid_access() {
    sim::MMU mmu;
    mmu.register_process(1, 8, 1, std::array<std::size_t, 1>{0});
    for (int pid : {0, -1, 2}) {
        try {
            mmu.access(pid, 0, 0);
            require(false, "PID inexistente aceptado");
        } catch (const std::invalid_argument&) {}
    }
    for (int index : {-1, 1}) {
        try {
            mmu.access(1, index, 0);
            require(false, "Indice invalido aceptado");
        } catch (const std::out_of_range&) {}
    }
    for (const auto& frame : mmu.frames())
        require(!frame.occupant, "Un acceso invalido modifico la RAM");
    check_mmu_mappings(mmu, 1);
}

void rr() {
    sim::Model model;
    require(model.create("P1", 5, 2) == 1, "Primer PID incorrecto");
    require(model.create("P2", 3, 1) == 2, "Segundo PID incorrecto");
    model.create("P3", 2, 3);
    for (int i = 0; i < 10; ++i) { model.step(); invariant(model); }
    require(execution(model) == std::vector<int>({1,1,2,2,3,3,1,1,2,1}), "Gantt RR incorrecto");
    const auto& processes = model.processes();
    require(processes.at(1).completion == 10 && processes.at(2).completion == 9 &&
            processes.at(3).completion == 6, "Tiempos finales RR incorrectos");
    require(processes.at(1).waiting == 5 && processes.at(2).waiting == 6 &&
            processes.at(3).waiting == 4, "Espera RR incorrecta");
    require(processes.at(1).first_run == 0 && processes.at(2).first_run == 2 &&
            processes.at(3).first_run == 4, "Respuesta RR incorrecta");
    model.step();
    require(model.history().back().pid == 0 && model.busy_ticks() == 10 && model.clock() == 11,
            "IDLE incorrecto");

    sim::Model boundary;
    boundary.create("Antes", 1);
    boundary.create("Exacto", 2);
    boundary.create("Despues", 3);
    for (int i = 0; i < 6; ++i) { boundary.step(); invariant(boundary); }
    require(execution(boundary) == std::vector<int>({1,2,2,3,3,3}), "Limites del quantum incorrectos");

    sim::Model unit;
    unit.set_policy(sim::Policy::RR, 1);
    unit.create("A", 2);
    unit.create("B", 2);
    for (int i = 0; i < 4; ++i) unit.step();
    require(execution(unit) == std::vector<int>({1,2,1,2}), "Quantum 1 incorrecto");
}

void srtf() {
    sim::Model model;
    model.set_policy(sim::Policy::SRTF);
    model.create("Job_A", 4, 2);
    model.step();
    model.create("Job_B", 2, 1);
    model.step();
    model.step();
    model.create("Job_C", 1, 3);
    for (int i = 0; i < 4; ++i) { model.step(); invariant(model); }
    require(execution(model) == std::vector<int>({1,2,2,3,1,1,1}), "Traza SRTF incorrecta");
    require(model.processes().at(1).waiting == 3 && model.processes().at(2).waiting == 0 &&
            model.processes().at(3).waiting == 0, "Metricas SRTF incorrectas");

    sim::Model tie;
    tie.set_policy(sim::Policy::SRTF);
    tie.create("Largo", 6);
    tie.step();
    tie.create("Corto", 2, 5);
    tie.step();
    tie.create("Igual", 1, 1);
    tie.step();
    require(tie.processes().at(2).completion == 3, "Un empate desapropio al actual");
    tie.step();
    require(tie.processes().at(3).completion == 4, "La prioridad altero SRTF");

    sim::Model ready_tie;
    ready_tie.set_policy(sim::Policy::SRTF);
    ready_tie.create("Primero", 2, 5);
    ready_tie.create("Segundo", 2, 1);
    ready_tie.step();
    require(ready_tie.processes().at(1).first_run == 0, "Desempate PID no determinista");
}

void batch() {
    sim::Model model;
    model.set_policy(sim::Policy::SRTF);
    model.load({{"Job_A", 4, 2, 0}, {"Job_B", 2, 1, 1}, {"Job_C", 1, 3, 3}});
    require(model.processes().at(2).state == sim::State::New, "Llegada futura no es NEW");
    for (int i = 0; i < 7; ++i) { model.step(); invariant(model); }
    require(execution(model) == std::vector<int>({1,2,2,3,1,1,1}), "Batch SRTF incorrecto");
    require(model.processes().at(1).waiting == 3, "Espera batch incorrecta");
    try {
        model.load({{"Valido", 1, 3, 7}, {"Pasado", 1, 3, 6}});
        require(false, "Se acepto llegada pasada");
    } catch (const std::invalid_argument&) {}
    require(model.processes().size() == 3 && model.create("Siguiente", 1) == 4,
            "Carga fallida altero procesos o PID");
    sim::Model idle;
    idle.load({{"Futuro", 1, 3, 3}});
    for (int i = 0; i < 4; ++i) { idle.step(); invariant(idle); }
    require(execution(idle) == std::vector<int>({0,0,0,1}), "No se respeto llegada con IDLE");
    require(idle.processes().at(1).waiting == 0 && idle.processes().at(1).first_run == 3,
            "NEW acumulo espera o respuesta");
    sim::Model rr_arrival;
    rr_arrival.load({{"A", 4, 3, 0}, {"B", 1, 3, 2}});
    for (int i = 0; i < 5; ++i) rr_arrival.step();
    require(execution(rr_arrival) == std::vector<int>({1,1,2,1,1}),
            "Llegada en limite de quantum incorrecta");
    sim::Model unordered;
    unordered.load({{"Tarde", 1, 3, 4}, {"Temprano", 1, 3, 1}});
    for (int i = 0; i < 5; ++i) unordered.step();
    require(execution(unordered) == std::vector<int>({0,2,0,0,1}), "Archivo desordenado incorrecto");
}

void switching() {
    sim::Model model;
    model.create("A", 5);
    model.create("B", 2);
    model.step();
    model.pause();
    require(model.processes().at(1).state == sim::State::Paused, "PAUSED no representado");
    model.set_policy(sim::Policy::SRTF);
    model.resume();
    model.step();
    require(model.processes().at(2).first_run == 1, "Cambio RR a SRTF no desapropio");
    model.set_policy(sim::Policy::RR, 1);
    for (int i = 0; i < 5; ++i) { model.step(); invariant(model); }
    require(model.busy_ticks() == 7 && model.processes().at(1).completion &&
            model.processes().at(2).completion, "Cambio de politica perdio procesos");
}

void boundary_states() {
    sim::Model rr;
    rr.create("A", 4);
    rr.create("B", 1);
    rr.resume();
    require(rr.processes().at(1).state == sim::State::Running && rr.clock() == 0,
            "start no despacho en t=0");
    rr.step(); rr.step();
    require(rr.processes().at(1).state == sim::State::Ready &&
            rr.processes().at(2).state == sim::State::Running, "RR no despacho en limite de quantum");
    require(rr.processes().at(2).remaining == 1 && !rr.processes().at(2).first_run,
            "Despacho consumio rafaga o fabrico respuesta");
    rr.pause();
    require(rr.processes().at(2).state == sim::State::Paused, "pause marco el proceso anterior");
    rr.resume(); rr.step();
    require(rr.processes().at(2).completion == 3 &&
            rr.processes().at(1).state == sim::State::Running, "No despacho tras finalizar");
    invariant(rr);

    sim::Model srtf;
    srtf.set_policy(sim::Policy::SRTF);
    srtf.load({{"A", 4, 2, 0}, {"B", 2, 1, 1}, {"C", 1, 3, 3}});
    srtf.resume();
    srtf.step();
    require(srtf.clock() == 1 && srtf.processes().at(1).state == sim::State::Ready &&
            srtf.processes().at(2).state == sim::State::Running, "SRTF no desapropio en t=1");
    require(srtf.processes().at(2).remaining == 2 && srtf.processes().at(2).waiting == 0,
            "Se consumio anticipadamente el siguiente tick");
    srtf.step(); srtf.step();
    require(srtf.processes().at(3).state == sim::State::Running, "No despacho llegada en t=3");
    for (int i = 0; i < 4; ++i) srtf.step();
    require(execution(srtf) == std::vector<int>({1,2,2,3,1,1,1}), "Cambio el Gantt al corregir estados");
    invariant(srtf);

    sim::Model idle;
    idle.load({{"Futuro", 1, 3, 2}});
    idle.step(); idle.step();
    require(idle.processes().at(1).state == sim::State::Running && idle.busy_ticks() == 0,
            "No despacho al salir de IDLE");

    sim::Runtime runtime;
    runtime.create("A", 8, 3);
    runtime.start();
    runtime.set_policy(sim::Policy::SRTF, 2);
    runtime.create("B", 3, 3);
    require(runtime.snapshot().processes().at(2).state == sim::State::Running,
            "create activo no actualizo el despacho");
    runtime.load({{"C", 1, 3, 0}});
    require(runtime.snapshot().processes().at(3).state == sim::State::Running,
            "load activo no actualizo el despacho");
    runtime.pause();
    const auto paused = runtime.snapshot();
    require(paused.clock() == 0 && paused.busy_ticks() == 0 && paused.history().empty(),
            "Replanificar avanzo el reloj");
}

void parser() {
    sim::Runtime runtime;
    const std::vector<std::string> invalid = {
        "create", "create X", "create X 0", "create X -1", "create X 1 0",
        "create X 1 6", "create X 1 2 extra", "create X 2x", "create X 1.5",
        "create X 9999999999999999999999999999999", "create X 1 9999999999999999999",
        "pcb", "pcb abc", "pcb 0", "pcb -1", "pcb 2147483648", "pcb 1", "pcb 1 extra",
        "set_sched", "set_sched FIFO", "set_sched rr", "set_sched RR 0",
        "set_sched RR -1", "set_sched SRTF 2", "set_sched RR 2 extra",
        "set_speed", "set_speed 49", "set_speed 5001", "set_speed abc",
        "ps extra", "gantt extra", "stats extra", "start extra", "pause extra",
        "help extra", "gui extra", "exit extra", "load", "load a b", "desconocido"
    };
    for (const auto& command : invalid) {
        std::ostringstream out;
        require(sim::execute_command(command, runtime, out), "Entrada invalida termino CLI");
        require(out.str().find("[ERROR") != std::string::npos, "Entrada invalida aceptada");
        require(runtime.snapshot().processes().empty(), "Entrada invalida creo procesos");
    }
    std::ostringstream out;
    sim::execute_command("create P1 5", runtime, out);
    require(runtime.snapshot().processes().at(1).priority == 3, "Prioridad por defecto incorrecta");
    sim::execute_command("set_sched RR", runtime, out);
    require(runtime.snapshot().quantum() == 2, "Quantum por defecto incorrecto");
    for (const auto& command : {"ps", "pcb 1", "gantt", "stats", "help", "load archivo.txt"})
        require(sim::execute_command(command, runtime, out), "Consulta termino CLI");
    require(out.str().find("N/A") != std::string::npos, "Metricas prematuras fabricadas");
    require(out.str().find("[ERROR") != std::string::npos, "Archivo inexistente aceptado");
    require(!sim::execute_command("exit", runtime, out), "exit no termino CLI");
}

void concurrency() {
    using namespace std::chrono;
    sim::Runtime runtime;
    runtime.launch();
    runtime.set_speed(50);
    runtime.create("Inicial", 50, 3);
    runtime.start();
    const auto deadline = steady_clock::now() + seconds(3);
    while (runtime.snapshot().clock() < 2 && steady_clock::now() < deadline)
        std::this_thread::sleep_for(milliseconds(5));
    require(runtime.snapshot().clock() >= 2, "Motor no avanzo");
    for (int i = 0; i < 100; ++i) {
        runtime.create("Concurrente", 1, 3);
        runtime.set_policy(i % 2 ? sim::Policy::RR : sim::Policy::SRTF, 2);
        invariant(runtime.snapshot());
    }
    runtime.pause();
    const auto frozen = runtime.snapshot();
    std::this_thread::sleep_for(milliseconds(120));
    require(runtime.snapshot().clock() == frozen.clock(), "pause no congelo el reloj");
    runtime.start();
    runtime.start();
    const auto resume_deadline = steady_clock::now() + seconds(2);
    while (runtime.snapshot().clock() == frozen.clock() && steady_clock::now() < resume_deadline)
        std::this_thread::sleep_for(milliseconds(5));
    require(runtime.snapshot().clock() > frozen.clock(), "start no reanudo");
    runtime.shutdown();
    runtime.join();
    require(runtime.error().empty(), "Fallo interno del motor");

    sim::Runtime slow;
    slow.launch();
    slow.set_speed(5000);
    slow.start();
    std::this_thread::sleep_for(milliseconds(30));
    const auto before_exit = steady_clock::now();
    slow.shutdown();
    slow.join();
    require(steady_clock::now() - before_exit < milliseconds(500), "exit espero el tick completo");

    sim::Runtime paused;
    paused.launch();
    paused.shutdown();
    paused.join();
}
}

int main() {
    try {
        mmu_registration();
        std::cout << "OK: RAM, tablas de paginas y registro MMU\n";
        using sim::ReplacementPolicy;
        mmu_replacement(ReplacementPolicy::FIFO, ReplacementPolicy::FIFO, 0);
        mmu_replacement(ReplacementPolicy::LRU, ReplacementPolicy::LRU, 1);
        mmu_replacement(ReplacementPolicy::FIFO, ReplacementPolicy::LRU, 1);
        mmu_replacement(ReplacementPolicy::LRU, ReplacementPolicy::FIFO, 0);
        mmu_replacement(ReplacementPolicy::LRU, ReplacementPolicy::LRU, 0, true);
        mmu_saturation(1);
        mmu_saturation(2);
        mmu_invalid_access();
        std::cout << "OK: paginacion, FIFO/LRU, saturacion y accesos invalidos\n";
        rr();
        srtf();
        batch();
        switching();
        boundary_states();
        parser();
        concurrency();
        std::cout << "OK: RR, SRTF, batch, PCB, cambios, CLI y concurrencia\n";
    } catch (const std::exception& ex) {
        std::cerr << "FALLO: " << ex.what() << '\n';
        return 1;
    }
}
