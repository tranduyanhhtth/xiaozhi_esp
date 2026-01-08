# Hướng dẫn nạp code cho ESP32 bằng VS Code (ESP-IDF)

## 1. Chuẩn bị môi trường

- Cài đặt **VS Code** và extension **ESP-IDF**.
- Ấn **F1** → chọn `ESP-IDF: Configure ESP-IDF extensions` → chọn **EXPRESS**.
- Chọn đường dẫn mong muốn để cài môi trường compile và nạp code.

  > Lưu ý: phiên bản ESP-IDF phải **>= 5.3** cho dự án này.

---

## 2. Compile và nạp code

### Xuất môi trường

Trong terminal, gọi file `export.bat` để export môi trường:

```powershell
C:\Users\HP\esp\v5.5.1\esp-idf\export.bat
```

Trên mac và linux

```bash
source ~/esp/v5.5.1/esp-idf/export.sh (Đường dẫn đến nơi lưu esp)
```

### Build dự án

- Di chuyển đến thư mục dự án (cùng cấp với `CMakeLists.txt` chính).
- Build dự án:

```bash
idf.py build
```

### Flash code

- Vào **Device Manager** để xem kit đang kết nối ở **COMx** nào.
- Nạp và theo dõi log/debug trực tiếp:

```bash
idf.py -p COMx flash monitor
```

> `-p COMx` chỉ cần khi chưa tìm thấy cổng COM (thường là lần nạp đầu).

---

## 3. Backup & Restore firmware

### Backup firmware

```bash
esptool.py --chip esp32s3 -p COMx -b 460800 read_flash 0x0 0x1000000 backup_firmware.bin
```

### Giải thích các tham số

- **esptool.py**
  → Công cụ của Espressif để giao tiếp với chip (UART/USB).
  → Hỗ trợ đọc/ghi flash, kiểm tra chip info, xóa flash, reset chip...

- **--chip esp32s3**
  → Chỉ định loại chip.

- **-p COMx**
  → Chọn cổng serial (ví dụ COM5).

- **-b 460800**
  → Baudrate (tốc độ nạp):

  - 115200 → mặc định, ổn định nhưng chậm.
  - 460800 hoặc 921600 → nhanh hơn, nhưng đôi khi kém ổn định.
  - Nếu gặp lỗi CRC → hạ xuống 115200.

- **read_flash**
  → Lệnh đọc dữ liệu từ flash (ngược lại là `write_flash` để nạp).

- **0x0**
  → Địa chỉ bắt đầu đọc trong flash.

  - `0x0` = đọc từ sector đầu tiên.
  - Nếu chỉ muốn đọc phân vùng app → địa chỉ thường là `0x10000`.

- **0x1000000**
  → Dung lượng cần đọc (byte, hex).

  - `0x1000000 = 16MB` → dành cho ESP32-S3 N16R8.
  - Nếu chip là 8MB → dùng `0x800000`.
  - Nếu chỉ cần phân vùng app → tham chiếu file `partitions.csv`.

- **backup_firmware.bin**
  → Tên file backup xuất ra.

## 4. Bổ sung

Những cấu hình chỉnh sửa bổ sung sau đã được cài đặt thành mặc định khi khởi tạo project; người sử dụng không cần phải tự sửa đổi. Thông tin chi tiết các thay đổi có thể xem ở dưới đây:

- **Cấu hình**
  → idf.py menuconfig : bật Host(NimBLE - BLE only)
- **Sửa thư viện**
  → 78__esp-wifi-connect: hàm StartAccessPoint() và Stop() trong wifi_configuration_ap.cc
  → Đọc chi tiết thay đổi tại: [esp-wifi-connect README](https://github.com/khanhtimn/esp-wifi-connect/blob/main/README.md)

## 5. Giao thức ESP BLE Provisioning (app ESP BLE Provisioning ↔ ESP32)

## Lớp vận chuyển (BLE Provisioning)

### BLE GATT Service

- **Service UUID**: do firmware cấu hình  
  (trong code đang set 128-bit UUID: `6E400001-B5A3-F393-E0A9-E50E24DCCA9E`).
- Mỗi _endpoint_ logic (`proto-ver`, `session`, `config`, `scan`, `state`, `custom`) được ánh xạ vào các **characteristic/attribute** dưới service này.
- App giao tiếp bằng **Protobuf**: ghi dữ liệu (Write) và nhận phản hồi (Notify/Indicate).

---

### Endpoint: proto-ver (phiên bản giao thức)

- **Yêu cầu/Phản hồi**: chứa chuỗi phiên bản giao thức.
- **Trường**:
  - `proto`: _string_ — ví dụ `"V0.1"` hoặc `"V1.0"`.

---

### Endpoint: session (đàm phán bảo mật)

- **Security 0 (không PoP)**: chỉ xác lập phiên trống, không có trường nhạy cảm.
- **Security 1 (PoP)**: bắt tay khóa (Curve25519) + xác minh PoP.
- **Trường điển hình**:
  - `client_pubkey`: _bytes_ — khóa công khai từ app.
  - `device_pubkey`: _bytes_ — khóa công khai từ thiết bị.
  - `device_random`: _bytes_ — giá trị ngẫu nhiên từ thiết bị.
  - `client_verifier`: _bytes_ — xác minh dựa trên PoP.
  - `sec_ver`: _uint32_ — phiên bản bảo mật (Sec0/Sec1).

**Mục tiêu**: sinh khóa phiên và xác minh PoP trước khi gửi Wi-Fi credentials. (đang để Security 0)

---

### Endpoint: prov-scan (quét Wi-Fi)

- **Trường yêu cầu**:
  - `blocking`: _bool_ — quét đồng bộ/không đồng bộ.
  - `passive`: _uint32 (ms)_ — dwell time kênh khi quét thụ động.
  - `group_channels`: _uint32_ — quét theo nhóm kênh (tùy firmware).
  - `period_ms`: _uint32_ — chu kỳ quét.
  - `start_index`, `count`: phân trang kết quả.
- **Trường phản hồi**:
  - `scanning`: _bool_ — đang quét hay không.
  - `results`: _uint32_ — tổng số kết quả.
  - `entries[]`: mảng mạng Wi-Fi, mỗi entry gồm:
    - `ssid`: _bytes_
    - `bssid`: _bytes[6]_
    - `channel`: _uint32_
    - `rssi`: _int32_
    - `auth`: _enum_ (OPEN/WEP/WPA_WPA2_PSK/WPA2_PSK/WPA3_SAE/...).

---

### Endpoint: prov-config (cấu hình Wi-Fi)

- **Trường yêu cầu**:
  - `ssid`: _bytes_
  - `passphrase`: _bytes_
  - `bssid`: _bytes_ (tùy chọn)
  - `channel`: _int32_ (tùy chọn)
- **Trường lệnh**:
  - `get_status` — yêu cầu trạng thái.
  - `set_config` — đặt ssid/passphrase (+ bssid/channel).
  - `apply_config` — áp dụng cấu hình và kết nối.
- **Trường phản hồi**:
  - `status`: _enum_ (SUCCESS / INVALID / FAILED / …).
  - `state`: _enum_ (IDLE / RUNNING / SUCCESS / FAILED).
  - `fail_reason`: _enum_ (AUTH_ERROR / AP_NOT_FOUND / HANDSHAKE_TIMEOUT / …).

---

### Endpoint: wifi-state (trạng thái Wi-Fi)

- **Trường phản hồi**:
  - `state`: _enum_ (DISCONNECTED / CONNECTING / CONNECTED / FAILED).
  - `fail_reason`: _enum_ (AUTH_ERROR / AP_NOT_FOUND / …).
  - `ip_addr`: _string_ (ví dụ `"192.168.1.100"`) khi CONNECTED.

---

### Endpoint: custom (tùy biến, nếu bật trong firmware)

- **Trường**:
  - `data`: _bytes_ — payload do ứng dụng/thiết bị định nghĩa.

---

### Luồng tương tác chuẩn

1. App scan BLE → tìm thiết bị theo tên hiển thị (ví dụ `"MDC-XXYY"`) và **Service UUID**.
2. Kết nối → `proto-ver`: trao đổi phiên bản giao thức.
3. `session`: đàm phán bảo mật (Sec0 hoặc Sec1 + PoP).
4. `prov-scan`: app có thể yêu cầu quét & hiển thị danh sách SSID.
5. `prov-config`: app gửi `ssid/passphrase` (+ tùy chọn bssid/channel) → `apply_config`.
6. `wifi-state` hoặc `prov-config.get_status`: app polling đến khi báo SUCCESS → nhận `ip_addr`.
7. App ngắt BLE sau khi thấy SUCCESS → thiết bị dừng provisioning.

---

### Trong code ESP-IDF

- **Nhận credentials**: event `WIFI_PROV_CRED_RECV` → ESP-IDF Wi-Fi manager tự set config & connect.
- **Báo SUCCESS**: event `WIFI_PROV_CRED_SUCCESS` → code đang hoãn ~5s để app kịp đọc.
- **Dừng phiên**: event `WIFI_PROV_END` sau khi stop provisioning.
