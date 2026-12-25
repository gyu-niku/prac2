import socket, time

HOST, PORT = "192.168.68.103", 49500

udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
for data in [
    b"",
    b"hello world",
    b"ITTOP|1|HELLO",
    b"ITTOP|2|HELLO|1|a|",
    b"\xff\xfe\x00" * 100,
]:
    udp.sendto(data, (HOST, PORT))

for data in [
    b"",
    b"just text\n",
    b"ITTOP|1|MSG|1|a\n",
    b"ITTOP|1|MSG|1|a|no newline",
    b"A" * 20000,
]:
    try:
        tcp = socket.create_connection((HOST, PORT))
        tcp.sendall(data)
        time.sleep(0.3)
        tcp.close()
    except OSError as e:
        print("TCP:", e)
print("Готово. Мусор отправлен по адрессу " + HOST)
