/*
 * Проверка приёма сигналов печати и режимов буфера против имитатора с --sim.
 * Собирается скриптом tools/test-events.sh, в рабочую сборку не входит.
 *
 * Запуск: test_events <порт> <signals|retry|receive>
 *   signals — сигналы AA/AB/AE доходят, порядок и содержимое верные, кадры
 *             склеенные и разорванные собираются правильно;
 *   retry   — при режиме «Отклонить» отказ 0x43 повторяется до успеха без дублей;
 *   receive — при режиме «Принимать» повтор НЕ делается, иначе получился бы дубль.
 */
#include "TIJPrinter.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

static int g_failed = 0;

static void check(const char* what, bool ok, const std::string& extra = std::string()) {
    printf("  %-52s %s %s\n", what, ok ? "ок " : "ОШИБКА", extra.c_str());
    if (!ok) ++g_failed;
}

static int send_label(TIJPrinter& p, const std::string& kiz, long depth, long timeout) {
    p.BeginPackage();
    p.AddField(0, "D");
    p.AddField(1, kiz);
    return p.SendLabel(depth, timeout);
}

/* Забирает сигналы, пока не наберётся want записей AE или не кончится время. */
static std::vector<TIJPrinter::TPrintEvent> collect(TIJPrinter& p, int wantAE, int maxMs) {
    std::vector<TIJPrinter::TPrintEvent> all;
    int ae = 0;
    for (int waited = 0; waited < maxMs && ae < wantAE; waited += 100) {
        p.PumpEvents(100);
        TIJPrinter::TPrintEvent ev;
        while (p.PopEvent(ev)) {
            if (ev.type == TIJ_SIG_CONTENTS) ++ae;
            all.push_back(ev);
        }
    }
    return all;
}

int main(int argc, char** argv) {
    const int port = (argc > 1) ? std::atoi(argv[1]) : 8010;
    const std::string mode = (argc > 2) ? argv[2] : "signals";

    TIJPrinter p;
    if (!p.Connect("127.0.0.1", port)) {
        printf("не удалось подключиться: %s\n", p.GetLastError().c_str());
        return 1;
    }

    if (mode == "signals") {
        check("УстановитьСигналы(1,1,1)", p.SetSignals(1, 1, 1) == 0, p.GetLastError());
        check("УстановитьОтказПриПереполнении(да)", p.SetRejectOnBufferFull(true) == 0);
        check("УстановитьСохранениеПоследнего(1)", p.SetKeepLastField(1) == 0);

        std::string d = p.DescribeSettings();
        printf("    настройки: %s\n", d.c_str());
        check("ПолучитьНастройки: AB включён", d.find("AB: вкл") != std::string::npos);
        check("ПолучитьНастройки: последнее поле = да", d.find("последнее поле: да") != std::string::npos);
        check("ПолучитьНастройки: отклонять", d.find("отклонять") != std::string::npos);
        check("УстановитьСохранениеПоследнего(0)", p.SetKeepLastField(0) == 0);
        d = p.DescribeSettings();
        check("ПолучитьНастройки: последнее поле = нет", d.find("последнее поле: нет") != std::string::npos);
        check("УстановитьСигналы(5,0,0) отвергается", p.SetSignals(5, 0, 0) == TIJ_ERR_PARAM);

        const int N = 5;
        for (int i = 1; i <= N; ++i) {
            const int code = send_label(p, "KIZ" + std::to_string(i), 3, 5000);
            check(("ОтправитьЭтикетку KIZ" + std::to_string(i)).c_str(), code == 0 || code == 0x42,
                  "код " + std::to_string(code));
        }

        std::vector<TIJPrinter::TPrintEvent> ev = collect(p, N, 6000);
        int aa = 0, ab = 0, ae = 0;
        std::vector<std::string> contents;
        for (size_t i = 0; i < ev.size(); ++i) {
            if (ev[i].type == TIJ_SIG_TRIGGER) ++aa;
            if (ev[i].type == TIJ_SIG_PRINTED) ++ab;
            if (ev[i].type == TIJ_SIG_CONTENTS) { ++ae; contents.push_back(ev[i].contents); }
        }
        printf("    получено сигналов: AA=%d AB=%d AE=%d\n", aa, ab, ae);
        check("пять сигналов AA (пришли до ответа на 1D)", aa == N);
        check("пять сигналов AB", ab == N);
        check("пять сигналов AE", ae == N);
        bool order = (ae == N);
        for (int i = 0; i < ae && i < N; ++i)
            if (contents[(size_t)i] != "D^KIZ" + std::to_string(i + 1)) order = false;
        check("содержимое AE по порядку, без пропусков и дублей", order);
        check("ничего не потеряно из очереди", p.DroppedEvents() == 0);
    }
    else if (mode == "retry") {
        check("УстановитьСигналы(0,0,1)", p.SetSignals(0, 0, 1) == 0);
        check("УстановитьОтказПриПереполнении(да)", p.SetRejectOnBufferFull(true) == 0);
        /* depth = 0: ожидание по счётчику выключено, работает только повтор по 0x43 */
        for (int i = 1; i <= 5; ++i) {
            const int code = send_label(p, "KIZ" + std::to_string(i), 0, 10000);
            check(("ОтправитьЭтикетку KIZ" + std::to_string(i)).c_str(), code == 0 || code == 0x42,
                  "код " + std::to_string(code));
        }
        std::vector<TIJPrinter::TPrintEvent> ev = collect(p, 5, 8000);
        std::vector<std::string> c;
        for (size_t i = 0; i < ev.size(); ++i)
            if (ev[i].type == TIJ_SIG_CONTENTS) c.push_back(ev[i].contents);
        bool ok = (c.size() == 5);
        for (size_t i = 0; ok && i < c.size(); ++i)
            if (c[i] != "D^KIZ" + std::to_string(i + 1)) ok = false;
        check("напечатаны ровно 5 кодов по порядку, дублей нет", ok,
              "напечатано " + std::to_string(c.size()));
    }
    else if (mode == "receive") {
        check("УстановитьСигналы(0,0,0)", p.SetSignals(0, 0, 0) == 0);
        check("УстановитьОтказПриПереполнении(нет)", p.SetRejectOnBufferFull(false) == 0);
        check("KIZ1 принят", send_label(p, "KIZ1", 0, 3000) == 0);
        check("KIZ2 принят (последнее место)", send_label(p, "KIZ2", 0, 3000) == 0x42);
        const int code = send_label(p, "KIZ3", 0, 3000);
        check("KIZ3: код 0x43 возвращён без повтора", code == 0x43, "код " + std::to_string(code));
        check("в тексте ошибки указан режим «Принимать»",
              p.GetLastError().find("Принимать") != std::string::npos, p.GetLastError());
        check("в буфере 2 записи, дубля нет", p.RequestBufferCount() == 2);
    }
    else {
        printf("неизвестный режим %s\n", mode.c_str());
        return 2;
    }

    printf(g_failed ? "\nОШИБОК: %d\n" : "\nОшибок нет\n", g_failed);
    return g_failed ? 1 : 0;
}
