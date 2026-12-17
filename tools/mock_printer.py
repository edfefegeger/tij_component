#!/usr/bin/env python3
"""
Имитатор принтера TIJ для проверки логики обмена без железа.

Слушает TCP-порт, разбирает кадры по протоколу (раздел 2.2), проверяет
контрольную сумму (раздел 2.4), отвечает ACK с кодом P_Status и тем же
идентификатором команды (раздел 2.3). Если контрольная сумма или структура
кадра неверны, отвечает NAK с кодом C_Status, как настоящий принтер.

Запуск:
    python3 tools/mock_printer.py --port 8010 [--slave 0] [--nak-status 0]
                                  [--buffer-used 8]

Параметры:
    --port        порт для прослушивания
    --nak-status  если задан, имитатор отвечает NAK с этим кодом на любую
                  команду. Применяется, чтобы проверить обработку отказа.
    --buffer-used сколько сообщений числится в буфере. Отдаётся в ответ на
                  команду 33 и служит для проверки ожидания свободного места.
"""

import argparse
import socket
import sys
import time

ESC = 0x1B
STX = 0x02
ETX = 0x03
ACK = 0x06
NAK = 0x15


def checksum(message: bytes) -> int:
    """2s-complement от суммы всех байтов сообщения по модулю 256."""
    return (0x100 - (sum(message) & 0xFF)) & 0xFF


def build_reply(kind: int, slave: int, status: int, cmd: int, extra: bytes = b"") -> bytes:
    head = bytes([ESC, kind, slave, status, cmd]) + extra + bytes([ESC, ETX])
    return head + bytes([checksum(head)])


def parse_frame(buf: bytes):
    """Возвращает (slave, cmd, data) или None с описанием ошибки."""
    if len(buf) < 7:
        return None, "кадр короче минимального"
    if buf[0] != ESC or buf[1] != STX:
        return None, "кадр не начинается с 1B 02"
    if buf[-3] != ESC or buf[-2] != ETX:
        return None, "кадр не заканчивается на 1B 03"
    expected = checksum(buf[:-1])
    if buf[-1] != expected:
        return None, f"контрольная сумма {buf[-1]:02X}, ожидалась {expected:02X}"
    return (buf[2], buf[3], buf[4:-3]), None


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=8010)
    ap.add_argument("--slave", type=int, default=0)
    ap.add_argument("--nak-status", type=int, default=None)
    ap.add_argument("--buffer-used", type=int, default=0,
                    help="сколько сообщений числится в буфере, ответ на команду 33")
    ap.add_argument("--once", action="store_true", help="завершиться после первого соединения")
    ap.add_argument("--sim", action="store_true",
                    help="имитировать буфер и настройки: команды 1D, 33, 35 меняют состояние, "
                         "принтер сам присылает сигналы AA, AB, AE")
    ap.add_argument("--buffer-size", type=int, default=3, help="глубина буфера при --sim")
    ap.add_argument("--receive-mode", action="store_true",
                    help="при --sim: режим переполнения «принимать» вместо «отклонять»")
    ap.add_argument("--drain-ms", type=int, default=0,
                    help="при --sim: раз в столько мс принтер «печатает» одну запись из буфера")
    ap.add_argument("--fragment", action="store_true",
                    help="при --sim: кадр AE уходит двумя кусками с паузой, как при дроблении TCP")
    args = ap.parse_args()

    # Состояние имитации. settings: AA, AB, AE, оставлять последнее, журнал, при переполнении.
    settings = [0, 0, 0, 0, 0, 1 if args.receive_mode else 0]
    queue = []
    last_drain = [time.monotonic()]

    def send_events(conn, slave, content):
        out = b""
        if settings[1] == 1:
            out += build_reply(ACK, slave, 0x00, 0xAB)
        if settings[2] == 1:
            ae = build_reply(ACK, slave, 0x00, 0xAE, content.encode("utf-8"))
            if args.fragment:
                if out:
                    conn.sendall(out)
                    out = b""
                conn.sendall(ae[:6])
                time.sleep(0.05)
                conn.sendall(ae[6:])
            else:
                out += ae
        if out:
            conn.sendall(out)

    def drain(conn, slave):
        if args.drain_ms <= 0 or not queue:
            return
        if (time.monotonic() - last_drain[0]) * 1000 < args.drain_ms:
            return
        last_drain[0] = time.monotonic()
        content = queue.pop(0)
        print(f"[mock] напечатано: {content!r}, в буфере осталось {len(queue)}", flush=True)
        send_events(conn, slave, content)

    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", args.port))
    srv.listen(1)
    print(f"[mock] слушаю 127.0.0.1:{args.port}", flush=True)

    while True:
        conn, addr = srv.accept()
        print(f"[mock] подключение от {addr[0]}:{addr[1]}", flush=True)
        buf = b""
        if args.sim:
            conn.settimeout(0.05)
        with conn:
            while True:
                try:
                    chunk = conn.recv(1024)
                except socket.timeout:
                    drain(conn, args.slave)
                    continue
                if not chunk:
                    break
                buf += chunk
                while len(buf) >= 7:
                    if buf[0] != ESC or buf[1] != STX:
                        print(f"[mock] мусор в потоке: {buf[:8].hex(' ')}", flush=True)
                        buf = b""
                        break
                    end = buf.find(bytes([ESC, ETX]), 2)
                    if end < 0:
                        break
                    frame, buf = buf[:end + 3], buf[end + 3:]
                    if len(frame) < 7:
                        continue
                    parsed, err = parse_frame(frame)
                    if parsed is None:
                        slave = frame[2] if len(frame) > 2 else 0
                        cmd = frame[3] if len(frame) > 3 else 0
                        print(f"[mock] ПЛОХОЙ КАДР: {err}", flush=True)
                        print(f"[mock]   байты: {frame.hex(' ').upper()}", flush=True)
                        conn.sendall(build_reply(NAK, slave, 0x01, cmd))
                        continue
                    slave, cmd, data = parsed
                    print(f"[mock] команда {cmd:02X}, адрес {slave}, данные {data.hex(' ').upper()}",
                          flush=True)
                    if args.nak_status is not None:
                        conn.sendall(build_reply(NAK, slave, args.nak_status, cmd))
                        print(f"[mock] ответ NAK, C_Status={args.nak_status:02X}", flush=True)
                    elif args.sim and cmd == 0x33:
                        conn.sendall(build_reply(ACK, slave, 0x00, cmd, bytes([len(queue)])))
                        print(f"[mock] ответ ACK на запрос буфера, в буфере {len(queue)}", flush=True)
                    elif args.sim and cmd == 0x35:
                        for i in range(6):
                            if data[i] != 0xFF:
                                settings[i] = data[i]
                        conn.sendall(build_reply(ACK, slave, 0x00, cmd, bytes(settings)))
                        print(f"[mock] настройки сейчас: {bytes(settings).hex(' ').upper()}", flush=True)
                    elif args.sim and cmd == 0x1D:
                        vals, pos = [], 1
                        for _ in range(data[0]):
                            ln = data[pos + 1]
                            vals.append(data[pos + 2:pos + 2 + ln].decode("utf-8", "replace"))
                            pos += 2 + ln
                        content = "^".join(vals)
                        if settings[0] == 1:
                            # фотоэлемент сработал раньше, чем принтер ответил на команду
                            conn.sendall(build_reply(ACK, slave, 0x00, 0xAA))
                        if len(queue) < args.buffer_size:
                            queue.append(content)
                            status = 0x42 if len(queue) == args.buffer_size else 0x00
                        elif settings[5] == 0:
                            status = 0x43            # отклонено, в буфер не попало
                        else:
                            queue.pop(0)             # вытеснена самая старая запись
                            queue.append(content)
                            status = 0x43
                        conn.sendall(build_reply(ACK, slave, status, cmd))
                        print(f"[mock] 1D {content!r}: ответ P_Status={status:02X}, "
                              f"в буфере {len(queue)}", flush=True)
                    elif cmd == 0x33:
                        # запрос числа сообщений в буфере: после команды идёт счётчик
                        used = max(0, min(255, args.buffer_used))
                        conn.sendall(build_reply(ACK, slave, 0x00, cmd, bytes([used])))
                        print(f"[mock] ответ ACK на запрос буфера, в буфере {used}", flush=True)
                    elif cmd == 0x35:
                        mode = "отклонять" if data[5] == 0x00 else "принимать с вытеснением"
                        conn.sendall(build_reply(ACK, slave, 0x00, cmd))
                        print(f"[mock] ответ ACK на настройку сигналов, при переполнении: {mode}",
                              flush=True)
                    else:
                        conn.sendall(build_reply(ACK, slave, 0x00, cmd))
                        print(f"[mock] ответ ACK, P_Status=00", flush=True)
        print("[mock] соединение закрыто", flush=True)
        if args.once:
            break

    srv.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
