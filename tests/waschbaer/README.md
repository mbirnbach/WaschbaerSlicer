# LAN agent tests

`test_lan_agent.cpp` covers the open LAN agent in `src/slic3r/Utils/WaschbaerLan/`.

The unit part needs no network: MQTT packet codec, SSDP parsing, and the print command JSON.

The integration part runs the real agent against local stand-ins for a printer:

- mosquitto with TLS on 127.0.0.1:8883, user `bblp`, password `12345678`
- vsftpd with implicit FTPS on 127.0.0.1:990
- `fake_printer.sh`, which answers `pushall` and `project_file` for serial `SN123`

It checks a wrong access code, connect and key pinning, status reports, a full upload plus print command with the printer's acknowledgement, cancel, SSDP discovery and a changed printer key.

```sh
# Ubuntu: apt install g++ libboost-dev libboost-log-dev libboost-filesystem-dev libssl-dev \
#                     libcurl4-openssl-dev nlohmann-json3-dev mosquitto mosquitto-clients vsftpd
mkdir -p /tmp/wb-inc && echo '#define SLIC3R_VERSION "02.09.02.50"' > /tmp/wb-inc/libslic3r_version.h
g++ -std=c++17 -DBOOST_LOG_DYN_LINK -Isrc -I/tmp/wb-inc tests/waschbaer/test_lan_agent.cpp \
    src/slic3r/Utils/WaschbaerLan/{MqttCodec,SsdpParser,LanAgent}.cpp -o /tmp/test_lan_agent \
    -lboost_log -lboost_filesystem -lboost_thread -lpthread -lssl -lcrypto -lcurl

/tmp/test_lan_agent                                   # unit tests only

sudo tests/waschbaer/setup_itest.sh                   # start broker, FTPS server, fake printer
WASCHBAER_ITEST=1 WASCHBAER_ITEST_FTPROOT=/tmp/waschbaer_itest/ftproot /tmp/test_lan_agent /tmp/waschbaer_itest/cfg

# key change must be refused: restart the broker with the second key, then
sudo pkill -f 'mosquitto -c' && mosquitto -c /tmp/waschbaer_itest/mosq_otherkey.conf &
WASCHBAER_ITEST=mismatch /tmp/test_lan_agent /tmp/waschbaer_itest/cfg
```

These don't prove compatibility with real printers. See `doc/waschbaer/LAN_MODE.md` for the hardware checklist.

## Camera tests

`test_camera.cpp` covers the open camera tunnel (`CameraTunnel`, `H264Rtp`): H.264 depacketizing, picture size, URL parsing and the key check. It needs no network.

```sh
cc -c src/miniz/miniz.c -o /tmp/miniz.o
g++ -std=c++17 -DBOOST_LOG_DYN_LINK -Isrc -I/tmp/wb-inc tests/waschbaer/test_camera.cpp \
    src/slic3r/Utils/WaschbaerLan/{MqttCodec,SsdpParser,LanAgent,H264Rtp,CameraTunnel,FtpsClient,ModelFile,PrinterStorage}.cpp \
    /tmp/miniz.o -o /tmp/test_camera \
    -lboost_log -lboost_filesystem -lboost_thread -lpthread -lssl -lcrypto -lcurl
/tmp/test_camera
```

To read a real printer's stream for a few seconds, pass a folder for the remembered keys and `-`, then type the URL, so that the access code stays out of the shell history:

```sh
/tmp/test_camera /tmp/wb-cfg -
bambu:///rtsps___bblp:<access code>@<ip>/streaming/live/1?proto=rtsps&device=<serial>
```

`fake_p1_camera.py` stands in for a P1/A1 printer, which sends JPEG pictures on port 6000 instead of RTSP. The trailing `play_start_ms` marks the URL as a camera URL, as in the app:

```sh
openssl req -x509 -newkey rsa:2048 -nodes -keyout /tmp/k.pem -out /tmp/c.pem -days 2 -subj /CN=SN9
tests/waschbaer/fake_p1_camera.py 16000 /tmp/c.pem /tmp/k.pem some_picture.jpg &
echo 'bambu:///local/127.0.0.1.?port=16000&user=bblp&passwd=12345678&device=SN9&play_start_ms=1' | /tmp/test_camera /tmp/wb-cfg -
```

## Storage tests

`test_storage.cpp` covers the file browser (`FtpsClient`, `ModelFile`, `PrinterStorage`): LIST parsing and reading the start of `.3mf` files. Build it like `test_camera`, with `test_storage.cpp` instead. Without arguments it needs no network.

With a folder for the remembered keys and `-` it reads a URL and then commands from stdin (see the top of the file). It goes through the same interface as the app. `delete` really deletes, so use it only on files you put there yourself.

```sh
/tmp/test_storage /tmp/wb-cfg -
bambu:///ftps/<ip>?port=990&user=bblp&passwd=<access code>&device=<serial>
list model
preview /some.gcode.3mf
```

`fake_ftps.py` stands in for a printer. With `p1` it can't send a file from the middle, like a P1S:

```sh
tests/waschbaer/fake_ftps.py 19901 /tmp/c.pem /tmp/k.pem /tmp/some_folder p1 &
printf '%s\n' 'bambu:///ftps/127.0.0.1?port=19901&user=bblp&passwd=12345678&device=SN9' 'list model' | /tmp/test_storage /tmp/wb-cfg -
```
