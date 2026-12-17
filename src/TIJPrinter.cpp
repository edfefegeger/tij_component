#include "../include/TIJPrinter.h"
#include <cstring>
#include <cstdio>
#include <chrono>

/* --- Время: нужно для ожидания свободного места в очереди принтера --- */

static long NowMs() {
    using namespace std::chrono;
    return (long)duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

static void SleepMs(long ms) {
    if (ms > 0)
        ::Sleep((unsigned long)ms);
}

/*
 * Признак того, что recv вернул управление по таймауту, а не из-за обрыва.
 * Windows: WSAETIMEDOUT 10060 или WSAEWOULDBLOCK 10035. Значение 11 (EAGAIN)
 * нужно только стенду проверки на Linux, среди кодов Winsock его нет.
 */
static bool IsTimeoutError(int err) {
    return err == 10060 || err == 10035 || err == 11;
}

/* --- Расшифровка кодов протокола --- */

/* P_Status приходит в ответе подтверждением, раздел 4.2.1 протокола. */
static const char* DescribePrinterStatus(uint8_t status) {
    switch (status) {
    case 0x00: return "ошибок нет";
    case 0x01: return "есть ошибки принтера";
    case 0x0B: return "недопустимое число подмодулей QR-кода";
    case 0x0D: return "не задан серийный номер";
    case 0x0E: return "в команде меньше полей, чем в сообщении";
    case 0x0F: return "ошибка учётной записи";
    case 0x10: return "сообщение с таким именем не найдено";
    case 0x11: return "печать уже запущена";
    case 0x12: return "печать не запущена";
    case 0x13: return "ошибка режима группировки";
    case 0x14: return "интервал печати меньше минимально допустимого";
    case 0x15: return "не удалось сохранить сообщение";
    case 0x16: return "ошибка выбора колонок";
    case 0x17: return "принтер в режиме внутренней скорости";
    case 0x18: return "не удалось задать горизонтальное разрешение";
    case 0x42: return "команда заняла последнее свободное место в буфере";
    case 0x43: return "буфер был полон";
    case 0xFD: return "истёк срок обслуживания";
    case 0xFE: return "принтер разблокирован";
    case 0xFF: return "принтер заблокирован";
    default:   return "расшифровки нет";
    }
}

/* C_Status приходит в ответе отказом, раздел 4.1 протокола. */
static const char* DescribeCommandStatus(uint8_t status) {
    switch (status) {
    case 0x06: return "неверное начало команды";
    case 0x07: return "неверное окончание команды";
    case 0x08: return "неверная контрольная сумма";
    case 0x09: return "в команде не указано ни одного поля";
    case 0x0A: return "неизвестный тип модуля";
    case 0x11: return "неизвестная принтеру команда";
    case 0x3C: return "неверный режим печати";
    default:   return "расшифровки нет";
    }
}

/* Код выводится и шестнадцатеричным, и десятичным: в протоколе он записан hex. */
static std::string FormatCode(const char* prefix, uint8_t code, const char* text) {
    char buf[192];
    std::snprintf(buf, sizeof(buf), "%s=0x%02X (%u): %s", prefix,
                  (unsigned)code, (unsigned)code, text);
    return std::string(buf);
}

/* --- Реализация --- */

TIJPrinter::TIJPrinter()
    : m_socket(INVALID_SOCKET), m_connected(false), m_slaveAddr(0x00),
      m_lastCommandStatus(-1), m_eventsDropped(0), m_rejectMode(-1)
{
    InitWinsock();
}

TIJPrinter::~TIJPrinter() {
    Disconnect();
    WSACleanup();
}

bool TIJPrinter::InitWinsock() {
    WSADATA wsaData;
    if (WSAStartup(MAKEWORD(2,2), &wsaData) != 0) {
        m_lastError = "не удалось инициализировать сеть, код WSAStartup";
        return false;
    }
    return true;
}

bool TIJPrinter::Connect(const std::string& ip, int port) {
    m_lastError.clear();
    m_lastCommandStatus = -1;
    m_rejectMode = -1;

    Disconnect();

    if (ip.empty()) {
        m_lastError = "не указан адрес принтера";
        return false;
    }

    m_socket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (m_socket == INVALID_SOCKET) {
        m_lastError = "не удалось создать сокет, код " + std::to_string(WSAGetLastError());
        return false;
    }
    DWORD timeout = 5000;
    setsockopt(m_socket, SOL_SOCKET, SO_RCVTIMEO, (char*)&timeout, sizeof(timeout));
    setsockopt(m_socket, SOL_SOCKET, SO_SNDTIMEO, (char*)&timeout, sizeof(timeout));

    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((u_short)port);
    if (inet_pton(AF_INET, ip.c_str(), &addr.sin_addr) != 1) {
        m_lastError = "неверный адрес принтера: " + ip;
        closesocket(m_socket);
        m_socket = INVALID_SOCKET;
        return false;
    }

    if (connect(m_socket, (sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR) {
        m_lastError = "принтер " + ip + ":" + std::to_string(port) +
                      " недоступен, код " + std::to_string(WSAGetLastError());
        closesocket(m_socket);
        m_socket = INVALID_SOCKET;
        return false;
    }
    m_connected = true;
    return true;
}

void TIJPrinter::Disconnect() {
    if (m_socket != INVALID_SOCKET) {
        closesocket(m_socket);
        m_socket = INVALID_SOCKET;
    }
    m_connected = false;
    m_rx.clear();
}

bool TIJPrinter::IsConnected() const { return m_connected; }

uint8_t TIJPrinter::CalcChecksum(const std::vector<uint8_t>& bytes) {
    uint32_t sum = 0;
    for (auto b : bytes) sum += b;
    return (uint8_t)(0x100 - (sum & 0xFF));
}

std::vector<uint8_t> TIJPrinter::BuildCommand(uint8_t cmdId, const std::vector<uint8_t>& data) {
    std::vector<uint8_t> pkt;
    pkt.push_back(TIJ_ESC);
    pkt.push_back(TIJ_STX);
    pkt.push_back(m_slaveAddr);
    pkt.push_back(cmdId);
    for (auto b : data) pkt.push_back(b);
    pkt.push_back(TIJ_ESC);
    pkt.push_back(TIJ_ETX);
    /*
     * Контрольная сумма считается от ВСЕХ байтов кадра, включая начальные
     * 1B 02 и конечные 1B 03 (раздел 2.4 протокола: "the modulo-256 sum of all
     * the bytes in the message"). В исходной версии первые два байта не
     * учитывались, поэтому каждый кадр уходил с неверной суммой и принтер
     * отвечал отказом.
     *
     * Проверка по примеру из протокола:
     *   1B 02 00 1D 01 01 0B 54 49 4A 20 50 72 69 6E 74 65 72 1B 03
     *   сумма всех байтов 450h, контрольная сумма 100h - 50h = B0h.
     */
    pkt.push_back(CalcChecksum(pkt));
    return pkt;
}

bool TIJPrinter::SendRaw(const std::vector<uint8_t>& data) {
    int sent = send(m_socket, (const char*)data.data(), (int)data.size(), 0);
    if (sent == SOCKET_ERROR) {
        m_lastError = "ошибка отправки, код " + std::to_string(WSAGetLastError());
        m_connected = false;
        return false;
    }
    return true;
}

/*
 * Достаёт из накопленных байтов один целый кадр. Принтер присылает не только
 * ответы на команды, но и сигналы печати (AA, AB, AE), причём в любой момент,
 * поэтому один recv мог захватить два кадра сразу или половину кадра. Кадр
 * считается целым, когда нашлись 1B 03 и верная контрольная сумма после них.
 */
static bool ExtractFrame(std::vector<uint8_t>& rx, std::vector<uint8_t>& frame) {
    for (;;) {
        size_t junk = 0;
        while (junk < rx.size() && rx[junk] != TIJ_ESC) ++junk;
        if (junk) rx.erase(rx.begin(), rx.begin() + junk);

        if (rx.size() < 2)
            return false;
        if (rx[1] != TIJ_ACK && rx[1] != TIJ_NAK) {
            rx.erase(rx.begin());            /* не начало кадра, ищем дальше */
            continue;
        }
        if (rx.size() < 8)                   /* самый короткий кадр: 8 байт */
            return false;

        for (size_t i = 5; i + 2 < rx.size(); ++i) {
            if (rx[i] != TIJ_ESC || rx[i + 1] != TIJ_ETX)
                continue;
            uint32_t sum = 0;
            for (size_t k = 0; k <= i + 1; ++k) sum += rx[k];
            const uint8_t expect = (uint8_t)(0x100 - (sum & 0xFF));
            if (rx[i + 2] == expect) {
                frame.assign(rx.begin(), rx.begin() + i + 3);
                rx.erase(rx.begin(), rx.begin() + i + 3);
                return true;
            }
        }

        if (rx.size() > 4096) {              /* конца нет слишком долго: это мусор */
            rx.erase(rx.begin());
            continue;
        }
        return false;
    }
}

int TIJPrinter::ReadFrame(int timeoutMs, std::vector<uint8_t>& frame) {
    if (timeoutMs < 0) timeoutMs = 0;
    const long deadline = NowMs() + timeoutMs;

    for (;;) {
        if (ExtractFrame(m_rx, frame))
            return 1;

        if (m_socket == INVALID_SOCKET) {
            m_lastError = "нет подключения к принтеру";
            return -1;
        }

        long rem = deadline - NowMs();
        if (rem < 1) rem = 1;                /* ноль в Winsock значит ждать бесконечно */
        DWORD timeout = (DWORD)rem;
        setsockopt(m_socket, SOL_SOCKET, SO_RCVTIMEO, (char*)&timeout, sizeof(timeout));

        uint8_t chunk[512];
        const int n = recv(m_socket, (char*)chunk, (int)sizeof(chunk), 0);
        if (n > 0) {
            m_rx.insert(m_rx.end(), chunk, chunk + n);
            continue;
        }
        if (n == 0) {
            m_lastError = "принтер закрыл соединение";
            m_connected = false;
            return -1;
        }

        const int err = WSAGetLastError();
        if (IsTimeoutError(err)) {
            if (NowMs() >= deadline)
                return 0;
            continue;
        }
        m_lastError = "ошибка приёма, код " + std::to_string(err);
        m_connected = false;
        return -1;
    }
}

bool TIJPrinter::StoreIfEvent(const std::vector<uint8_t>& f) {
    if (f.size() < 8 || f[1] != TIJ_ACK)
        return false;
    const uint8_t cmd = f[4];
    if (cmd != TIJ_SIG_TRIGGER && cmd != TIJ_SIG_PRINTED && cmd != TIJ_SIG_CONTENTS)
        return false;

    TPrintEvent ev;
    ev.type   = cmd;
    ev.status = f[3];
    if (cmd == TIJ_SIG_CONTENTS && f.size() > 8)
        ev.contents.assign((const char*)&f[5], f.size() - 8);

    if (m_events.size() >= (size_t)TIJ_EVENT_QUEUE_MAX) {
        m_events.pop_front();
        ++m_eventsDropped;
    }
    m_events.push_back(ev);
    return true;
}

int TIJPrinter::ReceiveFrame(int timeoutMs, uint8_t expectedCmd,
                             uint8_t* out, int maxLen, int* pStatus) {
    m_lastCommandStatus = -1;
    if (pStatus) *pStatus = 0;
    if (timeoutMs < 0) timeoutMs = 0;

    const long deadline = NowMs() + timeoutMs;
    std::vector<uint8_t> f;

    for (;;) {
        long rem = deadline - NowMs();
        if (rem < 0) rem = 0;

        const int r = ReadFrame((int)rem, f);
        if (r < 0)
            return TIJ_ERR_NETWORK;
        if (r == 0) {
            m_lastError = "нет ответа принтера за " + std::to_string(timeoutMs) + " мс";
            return TIJ_ERR_NETWORK;
        }

        if (f[1] == TIJ_NAK) {
            /* Отказ всегда относится к последней отправленной команде. */
            m_lastCommandStatus = f[3];
            m_lastError = FormatCode("отказ принтера, C_Status", f[3],
                                     DescribeCommandStatus(f[3]));
            return TIJ_ERR_NAK;
        }

        if (StoreIfEvent(f))
            continue;                        /* сигнал печати, ждём настоящий ответ */
        if (f[4] != expectedCmd)
            continue;                        /* запоздавший ответ на другую команду */

        if (pStatus) *pStatus = f[3];
        const int n = ((int)f.size() < maxLen) ? (int)f.size() : maxLen;
        for (int i = 0; i < n; ++i) out[i] = f[i];
        return (int)f.size();
    }
}

int TIJPrinter::ReceiveReply(uint8_t expectedCmd, int timeoutMs) {
    uint8_t buf[64] = {};
    int status = 0;
    const int len = ReceiveFrame(timeoutMs, expectedCmd, buf, (int)sizeof(buf), &status);
    if (len < 0) return len;
    return status;
}

/* --- Сигналы печати --- */

int TIJPrinter::PumpEvents(int timeoutMs) {
    if (!m_connected)
        return TIJ_ERR_NETWORK;

    int wait = timeoutMs;
    std::vector<uint8_t> f;
    for (int guard = 0; guard < 100000; ++guard) {
        const int r = ReadFrame(wait, f);
        if (r == 0)
            break;
        if (r < 0)
            return TIJ_ERR_NETWORK;
        StoreIfEvent(f);                     /* ответы без запроса отбрасываются */
        wait = 0;                            /* дальше берём только уже пришедшее */
    }
    return (int)m_events.size();
}

bool TIJPrinter::PopEvent(TPrintEvent& ev) {
    if (m_events.empty())
        return false;
    ev = m_events.front();
    m_events.pop_front();
    return true;
}

int  TIJPrinter::EventCount() const    { return (int)m_events.size(); }
long TIJPrinter::DroppedEvents() const { return m_eventsDropped; }

int TIJPrinter::StartPrint() {
    m_lastError.clear();
    if (!m_connected) { m_lastError = "нет подключения к принтеру"; return TIJ_ERR_NETWORK; }
    return SendRaw(BuildCommand(CMD_START_PRINT, {})) ? ReceiveReply(CMD_START_PRINT) : TIJ_ERR_NETWORK;
}

int TIJPrinter::StopPrint() {
    m_lastError.clear();
    if (!m_connected) { m_lastError = "нет подключения к принтеру"; return TIJ_ERR_NETWORK; }
    return SendRaw(BuildCommand(CMD_STOP_PRINT, {})) ? ReceiveReply(CMD_STOP_PRINT) : TIJ_ERR_NETWORK;
}

int TIJPrinter::ClearBuffer() {
    m_lastError.clear();
    if (!m_connected) { m_lastError = "нет подключения к принтеру"; return TIJ_ERR_NETWORK; }
    return SendRaw(BuildCommand(CMD_CLEAR_BUFFER, {})) ? ReceiveReply(CMD_CLEAR_BUFFER) : TIJ_ERR_NETWORK;
}

int TIJPrinter::SendField(long fieldId, const std::string& value) {
    m_lastError.clear();

    if (fieldId < 0 || fieldId > TIJ_MAX_VALUE_BYTES) {
        m_lastError = "номер поля " + std::to_string(fieldId) +
                      " вне диапазона 0..255, номер передаётся одним байтом";
        return TIJ_ERR_PARAM;
    }

    std::vector<TField> one;
    one.push_back(TField((uint8_t)fieldId, value));
    return SendFields(one);
}

/* --- Пакет полей --- */

void TIJPrinter::BeginPackage() {
    m_lastError.clear();
    m_pending.clear();
}

int TIJPrinter::AddField(long fieldId, const std::string& value) {
    m_lastError.clear();

    if (fieldId < 0 || fieldId > TIJ_MAX_VALUE_BYTES) {
        m_lastError = "номер поля " + std::to_string(fieldId) +
                      " вне диапазона 0..255, номер передаётся одним байтом";
        return TIJ_ERR_PARAM;
    }

    const std::string where = "поля " + std::to_string(fieldId);

    if (value.empty()) {
        m_lastError = "пустое значение для " + where +
                      ": протокол требует минимум один байт";
        return TIJ_ERR_PARAM;
    }
    if (value.size() > (size_t)TIJ_MAX_VALUE_BYTES) {
        m_lastError = "длина значения для " + where + " равна " +
                      std::to_string(value.size()) + " байт, допустимо не более " +
                      std::to_string(TIJ_MAX_VALUE_BYTES) +
                      ". Проверьте длину поля на принтере";
        return TIJ_ERR_PARAM;
    }
    if (m_pending.size() >= (size_t)TIJ_MAX_VALUE_BYTES) {
        m_lastError = "в пакете уже " + std::to_string(m_pending.size()) +
                      " полей, больше в один кадр не поместится";
        return TIJ_ERR_PARAM;
    }

    /* повторный вызов для того же номера заменяет значение, а не добавляет поле */
    for (size_t i = 0; i < m_pending.size(); ++i) {
        if (m_pending[i].first == (uint8_t)fieldId) {
            m_pending[i].second = value;
            return 0;
        }
    }

    m_pending.push_back(TField(fieldId, value));
    return 0;
}

int TIJPrinter::SendPackage() {
    if (m_pending.empty()) {
        m_lastError = "пакет пуст, сначала добавьте поля";
        return TIJ_ERR_PARAM;
    }

    const std::vector<TField> fields = m_pending;
    const int code = SendFields(fields);
    m_pending.clear();          /* отправка была попыткой, пакет всегда разбирается */
    return code;
}

/*
 * Все поля этикетки уходят одним кадром 1D (раздел 3.5.18 протокола):
 *
 *   1B 02 <адрес> 1D <число полей> <номер поля> <длина значения> <значение> ... 1B 03 <сумма>
 *
 * Одна команда занимает в буфере принтера одно место, поэтому поля этикетки
 * нельзя отправлять по одному: при буфере на N сообщений очередь переполнится
 * в N раз быстрее, а при настройке "вытеснять старое" на этикетку уедут
 * чужие данные.
 */
int TIJPrinter::SendFields(const std::vector<TField>& fields) {
    m_lastError.clear();

    /*
     * m_lastCommandStatus здесь не сбрасывается: если параметры неверны и
     * команда не ушла, расшифровка последнего отказа принтера должна остаться
     * доступной. Сбрасывает его ReceiveReply при каждой реальной отправке.
     */

    if (!m_connected) {
        m_lastError = "нет подключения к принтеру";
        return TIJ_ERR_NETWORK;
    }
    if (fields.empty()) {
        m_lastError = "пакет пуст, сначала добавьте поля";
        return TIJ_ERR_PARAM;
    }
    if (fields.size() > (size_t)TIJ_MAX_VALUE_BYTES) {
        m_lastError = "полей в пакете " + std::to_string(fields.size()) +
                      ", допустимо не более " + std::to_string(TIJ_MAX_VALUE_BYTES);
        return TIJ_ERR_PARAM;
    }

    std::vector<uint8_t> data;
    data.push_back((uint8_t)fields.size());

    for (size_t i = 0; i < fields.size(); ++i) {
        const uint8_t     id  = fields[i].first;
        const std::string& val = fields[i].second;
        const std::string where = "поля " + std::to_string((unsigned)id);

        if (val.empty()) {
            m_lastError = "пустое значение для " + where +
                          ": протокол требует минимум один байт";
            return TIJ_ERR_PARAM;
        }
        if (val.size() > TIJ_MAX_VALUE_BYTES) {
            m_lastError = "длина значения для " + where + " равна " +
                          std::to_string(val.size()) + " байт, допустимо не более " +
                          std::to_string(TIJ_MAX_VALUE_BYTES) + ". Проверьте длину поля на принтере";
            return TIJ_ERR_PARAM;
        }

        data.push_back(id);
        data.push_back((uint8_t)val.size());
        for (char c : val) data.push_back((uint8_t)c);
    }

    return SendRaw(BuildCommand(CMD_FIELD_DATA, data)) ? ReceiveReply(CMD_FIELD_DATA) : TIJ_ERR_NETWORK;
}

/* --- Очередь буфера --- */

/*
 * Запрос числа сообщений в буфере, команда 33 (раздел 3.5.30 протокола).
 * Ответ: 1B 06 <адрес> <P_Status> 33 <число сообщений> 1B 03 <сумма>,
 * число сообщений лежит в пятом байте.
 */
int TIJPrinter::RequestBufferCount() {
    m_lastError.clear();

    if (!m_connected) {
        m_lastError = "нет подключения к принтеру";
        return TIJ_ERR_NETWORK;
    }

    if (!SendRaw(BuildCommand(CMD_BUFFER_COUNT, {})))
        return TIJ_ERR_NETWORK;

    uint8_t frame[64] = {};
    int status = 0;
    const int len = ReceiveFrame(2000, CMD_BUFFER_COUNT, frame, (int)sizeof(frame), &status);
    if (len < 0)
        return len;

    if (len < 6 || frame[4] != CMD_BUFFER_COUNT) {
        m_lastError = "неожиданный ответ принтера на запрос буфера";
        return TIJ_ERR_NETWORK;
    }

    return frame[5];
}

/*
 * Отправка этикетки с ожиданием свободного места в очереди.
 *
 * Принтер держит в буфере до N сообщений (настройка буфера на самом принтере)
 * и забирает по одному на каждую напечатанную этикетку. Если очередь
 * переполнить, принтер либо отклонит команду, либо вытеснит самую старую
 * запись и напечатает на этикетке чужой код. Поэтому перед отправкой
 * спрашиваем занятость и ждём, пока место освободится.
 */
/*
 * P_Status 0x42 = буфер занял последнее место (команда принята, но место кончилось).
 * P_Status 0x43 = буфер был полон, команда ОТКЛОНЕНА.
 *
 * Старая логика: ждала пока used < depth, но при буфере принтера = 1 и depth = 8
 * условие выполнялось сразу, команда уходила, принтер возвращал 0x43 и КИЗ терялся.
 *
 * Новая логика:
 * 1. Перед отправкой ждём пока RequestBufferCount() < depth (как раньше).
 * 2. После отправки: если принтер вернул 0x43 (буфер полон) — спим и повторяем
 *    отправку того же пакета до истечения таймаута.
 */
int TIJPrinter::SendLabel(long depth, long timeoutMs) {
    m_lastError.clear();

    if (m_pending.empty()) {
        m_lastError = "пакет пуст, сначала добавьте поля";
        return TIJ_ERR_PARAM;
    }

    const long wait     = (timeoutMs > 0) ? timeoutMs : (long)TIJ_QUEUE_WAIT_MS;
    const long deadline = NowMs() + wait;

    /* Шаг 1: ждём пока в буфере меньше depth сообщений (если depth задан). */
    if (depth > 0) {
        for (;;) {
            const int used = RequestBufferCount();
            if (used < 0)
                break;      /* занятость неизвестна, пробуем отправить */
            if (used < depth)
                break;
            if (NowMs() >= deadline) {
                m_lastError = "в буфере принтера " + std::to_string(used) +
                              " сообщений, свободного места не появилось за " +
                              std::to_string(wait) + " мс";
                return TIJ_ERR_BUSY;
            }
            SleepMs(TIJ_QUEUE_POLL_MS);
        }
    }

    /* Шаг 2: отправляем; при 0x43 (буфер был полон, команда отклонена) повторяем. */
    for (;;) {
        /* Сохраняем пакет: SendPackage очищает m_pending после вызова. */
        const std::vector<TField> snapshot = m_pending;

        int code = SendPackage();

        if (code != 0x43) {
            /* 0x00 = успех, 0x42 = принято (последнее место), ошибки — возвращаем как есть. */
            return code;
        }

        /*
         * Код 43 принтер возвращает в обоих режимах (раздел 3.5.18 протокола).
         * В режиме "Отклонить" команда выброшена, и повтор правильный. В режиме
         * "Принимать" команда ПРИНЯТА, а вытеснен самый старый код. Повтор в
         * этом случае отправил бы тот же КИЗ ещё раз, то есть дубль. Поэтому
         * режим выясняем, и повторяем только при "Отклонить".
         */
        if (m_rejectMode < 0) {
            const uint8_t ask[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
            uint8_t cur[6] = {};
            if (Command35(ask, cur) >= 0 && cur[5] <= 1)
                m_rejectMode = (cur[5] == 0x00) ? 1 : 0;
        }
        if (m_rejectMode != 1) {
            m_lastError = (m_rejectMode == 0)
                ? "режим буфера «Принимать»: код принят, но самый старый код в буфере вытеснен. "
                  "Включите «Отклонить» (УстановитьОтказПриПереполнении)"
                : "буфер был полон, режим переполнения неизвестен: повтор не делаем, "
                  "чтобы не получить дубль. Включите «Отклонить»";
            return code;
        }

        /* Буфер был полон — восстанавливаем пакет и ждём. */
        m_pending = snapshot;

        if (NowMs() >= deadline) {
            m_lastError = "буфер принтера полон, команда не принята за " +
                          std::to_string(wait) + " мс";
            return TIJ_ERR_BUSY;
        }
        SleepMs(TIJ_QUEUE_POLL_MS);
    }
}

/*
 * Команда 35 (раздел 3.5.31 протокола): шесть однобайтовых значений подряд.
 *   0 сигнал фотоэлемента (AA)      00 выкл, 01 вкл, FF не менять
 *   1 сигнал конца печати (AB)      00 выкл, 01 вкл, FF не менять
 *   2 сигнал содержимого (AE)       00 выкл, 01 вкл, FF не менять
 *   3 оставлять последнее поле      00 нет,  01 да,  FF не менять
 *   4 журнал печати                 00 выкл, 01 вкл, FF не менять
 *   5 при переполнении буфера       00 отклонять, 01 принимать, FF не менять
 * В ответе принтер возвращает те же шесть полей. Если все шесть отправить как
 * FF, ничего не изменится, и ответ покажет текущие значения.
 */
int TIJPrinter::Command35(const uint8_t in[6], uint8_t out[6]) {
    m_lastError.clear();

    if (!m_connected) {
        m_lastError = "нет подключения к принтеру";
        return TIJ_ERR_NETWORK;
    }

    if (!SendRaw(BuildCommand(CMD_TRIGGER_SIG, std::vector<uint8_t>(in, in + 6))))
        return TIJ_ERR_NETWORK;

    uint8_t frame[64] = {};
    int status = 0;
    const int len = ReceiveFrame(2000, CMD_TRIGGER_SIG, frame, (int)sizeof(frame), &status);
    if (len < 0)
        return len;

    if (out) {
        for (int i = 0; i < 6; ++i) out[i] = 0xFF;
        if (len >= 14)                       /* 1B 06 адрес статус 35 + 6 значений + 1B 03 сумма */
            for (int i = 0; i < 6; ++i) out[i] = frame[5 + i];
    }
    return status;
}

int TIJPrinter::SetRejectOnBufferFull(bool reject) {
    uint8_t in[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    in[5] = reject ? 0x00 : 0x01;

    const int code = Command35(in, nullptr);
    if (code == 0)
        m_rejectMode = reject ? 1 : 0;
    return code;
}

static bool SignalArg(int v, uint8_t* out) {
    if (v == -1) { *out = 0xFF; return true; }
    if (v == 0 || v == 1) { *out = (uint8_t)v; return true; }
    return false;
}

int TIJPrinter::SetSignals(int trigger, int printed, int contents) {
    uint8_t in[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    if (!SignalArg(trigger, &in[0]) || !SignalArg(printed, &in[1]) ||
        !SignalArg(contents, &in[2])) {
        m_lastError = "значения сигналов: 0 выключить, 1 включить, -1 не менять";
        return TIJ_ERR_PARAM;
    }
    return Command35(in, nullptr);
}

int TIJPrinter::SetKeepLastField(int keep) {
    uint8_t in[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    if (!SignalArg(keep, &in[3])) {
        m_lastError = "значение: 0 не оставлять последнее поле, 1 оставлять, -1 не менять";
        return TIJ_ERR_PARAM;
    }
    return Command35(in, nullptr);
}

std::string TIJPrinter::DescribeSettings() {
    const uint8_t ask[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    uint8_t cur[6] = {};
    const int code = Command35(ask, cur);
    if (code < 0)
        return std::string();

    bool any = false;
    for (int i = 0; i < 6; ++i) if (cur[i] != 0xFF) any = true;
    if (!any) {
        m_lastError = "принтер не вернул текущие значения настроек";
        return std::string();
    }
    if (cur[5] <= 1)
        m_rejectMode = (cur[5] == 0x00) ? 1 : 0;

    auto onoff = [](uint8_t v) -> std::string {
        if (v == 0x00) return "выкл";
        if (v == 0x01) return "вкл";
        char b[16]; std::snprintf(b, sizeof(b), "0x%02X", (unsigned)v);
        return b;
    };
    std::string r;
    r += "сигнал фотоэлемента AA: " + onoff(cur[0]);
    r += "; сигнал конца печати AB: " + onoff(cur[1]);
    r += "; сигнал содержимого AE: " + onoff(cur[2]);
    r += "; оставлять последнее поле: " + std::string(cur[3] == 0x01 ? "да" : cur[3] == 0x00 ? "нет" : "?");
    r += "; журнал печати: " + onoff(cur[4]);
    r += "; при переполнении буфера: " + std::string(cur[5] == 0x00 ? "отклонять" : cur[5] == 0x01 ? "принимать" : "?");
    return r;
}

std::string TIJPrinter::GetLastError() const { return m_lastError; }

std::string TIJPrinter::DescribeCode(int code) const {
    if (code >= 0)
        return FormatCode("P_Status", (uint8_t)code, DescribePrinterStatus((uint8_t)code));

    switch (code) {
    case TIJ_ERR_NETWORK:
        return "нет ответа принтера: таймаут 2 секунды, обрыв связи или нераспознанный ответ";
    case TIJ_ERR_NAK:
        if (m_lastCommandStatus >= 0)
            return FormatCode("отказ принтера, C_Status", (uint8_t)m_lastCommandStatus,
                              DescribeCommandStatus((uint8_t)m_lastCommandStatus));
        return "отказ принтера, причина в тексте последней ошибки";
    case TIJ_ERR_PARAM:
        return "параметры неверны, команда принтеру не отправлялась";
    case TIJ_ERR_BUSY:
        return "буфер принтера полон, свободного места не появилось за отведённое время";
    default:
        return "неизвестный код";
    }
}
