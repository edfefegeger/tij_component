#pragma once
#include <string>
#include <vector>
#include <utility>
#include <cstdint>
#include <deque>

#ifdef _WIN32
    #include <winsock2.h>
    #include <ws2tcpip.h>
    #pragma comment(lib, "ws2_32.lib")
#endif

#define TIJ_ESC          0x1B
#define TIJ_STX          0x02
#define TIJ_ETX          0x03
#define TIJ_ACK          0x06
#define TIJ_NAK          0x15

#define CMD_START_PRINT  0x11
#define CMD_STOP_PRINT   0x12
#define CMD_FIELD_DATA   0x1D
#define CMD_CLEAR_BUFFER 0x21
#define CMD_BUFFER_COUNT 0x33
#define CMD_TRIGGER_SIG  0x35

/*
 * Сообщения, которые принтер присылает сам, без запроса (разделы 3.1-3.3 протокола).
 * Выглядят как ответ ACK, но на месте идентификатора команды стоит код сигнала.
 */
#define TIJ_SIG_TRIGGER  0xAA   /* сработал фотоэлемент, печать началась */
#define TIJ_SIG_PRINTED  0xAB   /* печать этикетки закончена */
#define TIJ_SIG_CONTENTS 0xAE   /* напечатанное содержимое, модули через "^" */

/* Сколько сигналов хранить, пока 1С их не заберёт. При переполнении старые теряются. */
#define TIJ_EVENT_QUEUE_MAX 10000

/*
 * Коды возврата методов.
 * Неотрицательное значение это статус принтера P_Status из ответа подтверждением.
 */
#define TIJ_ERR_NETWORK  (-1)   /* ответа нет: таймаут, обрыв, нераспознанный кадр */
#define TIJ_ERR_NAK      (-2)   /* принтер ответил отказом, причина в C_Status */
#define TIJ_ERR_PARAM    (-3)   /* параметры неверны, команда не отправлялась */
#define TIJ_ERR_BUSY     (-4)   /* очередь принтера не освободилась за отведённое время */

/* Ожидание свободного места в очереди: как часто спрашивать и сколько ждать всего. */
#define TIJ_QUEUE_POLL_MS   200
#define TIJ_QUEUE_WAIT_MS   60000

/* Длина значения поля в кадре передаётся одним байтом. */
#define TIJ_MAX_VALUE_BYTES 255

/* Кодировка значения при отправке в принтер. */
#define TIJ_ENC_UTF8     0      /* поля с кодировщиком ASCII */
#define TIJ_ENC_UTF16LE  1      /* поля с кодировщиком Unicode */

class TIJPrinter {
public:
    /* Номер поля и значение в байтах той кодировки, которая нужна принтеру. */
    typedef std::pair<uint8_t, std::string> TField;

    /* Сигнал печати от принтера: type — TIJ_SIG_*, status — P_Status, contents только у AE. */
    struct TPrintEvent {
        uint8_t     type;
        uint8_t     status;
        std::string contents;
    };

    TIJPrinter();
    ~TIJPrinter();

    bool Connect(const std::string& ip, int port = 8010);
    void Disconnect();
    bool IsConnected() const;

    int StartPrint();
    int StopPrint();
    int ClearBuffer();

    /* Отправка одного поля отдельной командой. Номер поля проверяется здесь. */
    int SendField(long fieldId, const std::string& value);

    /* Пакет: несколько полей уходят одним кадром, занимая одно место в буфере. */
    void BeginPackage();
    int  AddField(long fieldId, const std::string& value);
    int  SendPackage();

    /*
     * Отправка этикетки с ожиданием свободного места в очереди принтера.
     * depth — сколько сообщений разрешено держать в буфере, 0 значит не ждать.
     * timeoutMs — сколько всего ждать освобождения места, 0 значит взять умолчание.
     */
    int SendLabel(long depth, long timeoutMs);

    /* Сколько сообщений сейчас в буфере принтера, команда 33. */
    int RequestBufferCount();

    /* Режим переполнения буфера, команда 35: запретить вытеснение старой записи. */
    int SetRejectOnBufferFull(bool reject);

    /*
     * Сигналы принтера, команда 35. Значения 0 выключить, 1 включить, -1 не менять.
     * trigger  : AA, фотоэлемент сработал
     * printed  : AB, печать закончена
     * contents : AE, напечатанное содержимое
     */
    int SetSignals(int trigger, int printed, int contents);

    /* Оставлять ли последнее поле при пустом буфере, команда 35: 0 нет, 1 да. */
    int SetKeepLastField(int keep);

    /* Текущие настройки команды 35 одной строкой. Пустая строка значит ошибку. */
    std::string DescribeSettings();

    /*
     * Приём сигналов печати. Принтер присылает их сам, поэтому компонента читает
     * сокет здесь и внутри любой команды. Всё прочитанное складывается в очередь.
     * timeoutMs — сколько ждать новых данных, 0 значит только то, что уже пришло.
     * Возвращает число сигналов в очереди или отрицательный код при обрыве связи.
     */
    int  PumpEvents(int timeoutMs);
    bool PopEvent(TPrintEvent& ev);
    int  EventCount() const;
    long DroppedEvents() const;

    std::string GetLastError() const;

    /* Расшифровка кода возврата: P_Status, C_Status и кодов компоненты. */
    std::string DescribeCode(int code) const;

private:
    SOCKET      m_socket;
    bool        m_connected;
    std::string m_lastError;
    uint8_t     m_slaveAddr;
    int         m_lastCommandStatus;  /* C_Status последнего отказа, для расшифровки */
    std::vector<TField> m_pending;    /* накопленные поля пакета */
    std::vector<uint8_t> m_rx;        /* принятые байты, из них собираются кадры */
    std::deque<TPrintEvent> m_events; /* сигналы печати, ждущие 1С */
    long        m_eventsDropped;      /* сколько сигналов потеряно из-за переполнения очереди */
    int         m_rejectMode;         /* режим переполнения буфера: 1 отклонять, 0 принимать, -1 неизвестно */

    int SendFields(const std::vector<TField>& fields);
    std::vector<uint8_t> BuildCommand(uint8_t cmdId, const std::vector<uint8_t>& data);
    uint8_t CalcChecksum(const std::vector<uint8_t>& bytes);
    bool    SendRaw(const std::vector<uint8_t>& data);

    /*
     * Достаёт из потока один целый кадр принтера (ACK или NAK). Кадр считается
     * целым, когда нашлись 1B 03 и после них верная контрольная сумма.
     * Возвращает 1 если кадр получен, 0 если за время ничего не пришло,
     * -1 при обрыве связи.
     */
    int     ReadFrame(int timeoutMs, std::vector<uint8_t>& frame);

    /* Если кадр это сигнал AA/AB/AE, кладёт его в очередь и возвращает true. */
    bool    StoreIfEvent(const std::vector<uint8_t>& frame);

    /*
     * Читает ответ принтера на команду expectedCmd. Сигналы печати, пришедшие
     * раньше, уходят в очередь, а запоздавшие ответы на другие команды
     * пропускаются. Возвращает длину кадра или отрицательный код ошибки.
     * В pStatus кладёт P_Status для подтверждения или C_Status для отказа.
     */
    int     ReceiveFrame(int timeoutMs, uint8_t expectedCmd, uint8_t* out, int maxLen, int* pStatus);
    int     ReceiveReply(uint8_t expectedCmd, int timeoutMs = 2000);

    /* Команда 35 целиком: шесть значений на входе, шесть текущих значений на выходе. */
    int     Command35(const uint8_t in[6], uint8_t out[6]);
    bool    InitWinsock();
};
