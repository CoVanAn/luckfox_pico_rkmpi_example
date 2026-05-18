# Hướng dẫn Triển khai RetinaFace NPU với Camera IMOU trên Luckfox Pico

Dự án này triển khai hệ thống nhận diện khuôn mặt thời gian thực sử dụng NPU của Luckfox Pico (RV1106), lấy luồng video trực tiếp từ camera IMOU thông qua giao thức RTSP.

Hiện tại đang test với điều kiện khi nhận mặt thì bật màn hình, khi không nhận mặt thì tắt màn hình sau 5s.

## 1. Các tính năng cốt lõi đã triển khai

- **RTSP Client (C++ Native):** Tự xây dựng trình nhận RTSP qua TCP Interleaved, không phụ thuộc vào thư viện bên ngoài.
- **Xác thực Digest:** Hỗ trợ cơ chế bảo mật Digest Authentication của camera IMOU (xử lý 401 Unauthorized).
- **Xử lý luồng H264 nâng cao:**
  - Tự động ghép các mảnh NAL unit (FU-A Fragmentation).
  - Trích xuất SPS/PPS từ SDP để khởi tạo bộ giải mã phần cứng ngay lập tức.
  - Cơ chế **Heartbeat (OPTIONS)** mỗi 30 giây để duy trì kết nối ổn định lâu dài.
- **Giải mã phần cứng (VDEC):** Sử dụng Rockchip MPI để giải mã H264 trực tiếp trên chip, giảm tải tối đa cho CPU.
- **NPU Inference:** Chạy mô hình RetinaFace trên NPU với tốc độ ~23-25 FPS.
- **Điều khiển màn hình:** Tự động gửi lệnh WAKE/SLEEP tới dịch vụ web admin cục bộ dựa trên sự hiện diện của khuôn mặt.

## 2. Cấu trúc thư mục

Nguồn nằm tại: `example/luckfox_pico_rtsp_retinaface_imou/`

- `src/main.cc`: Luồng logic chính (AI loop, VDEC interface, Screen control).
- `src/rtsp_client.cc`: Trình nhận RTSP và xử lý gói tin RTP.
- `src/retinaface.cc`: Xử lý hậu kỳ cho mô hình RetinaFace.
- `include/`: Các file header định nghĩa giao diện.

## 3. Hướng dẫn Build

Thực hiện trên máy tính (Ubuntu/Linux):

```bash
# 1. Export đường dẫn SDK (Thay đổi theo máy của bạn)
export LUCKFOX_SDK_PATH=/media/covanan/data/Wokr/KisGroup/Develop/luckfox-pico

# 2. Chạy script build
cd /media/covanan/data/Wokr/KisGroup/Develop/luckfox_pico_rkmpi_example
./build.sh

# 3. Lựa chọn các option:
# - Chọn (1) uclibc
# - Chọn (5) luckfox_pico_rtsp_retinaface_imou
```

Sau khi build xong, kết quả nằm trong thư mục: `install/uclibc/luckfox_pico_rtsp_retinaface_imou_demo/`

## 4. Hướng dẫn Chạy trên Luckfox Pico

### Bước 1: Copy dữ liệu lên bo mạch

Sử dụng SCP hoặc Terminus để copy toàn bộ thư mục demo lên `/root/` của Luckfox.

### Bước 2: Cấp quyền thực thi

```bash
cd /root/luckfox_pico_rtsp_retinaface_imou_demo
chmod +x luckfox_pico_rtsp_retinaface_imou
```

### Bước 3: Chạy ứng dụng

Sử dụng URL RTSP của camera IMOU (thay `admin` và `SAFETY_CODE` tương ứng):

```bash
./luckfox_pico_rtsp_retinaface_imou "rtsp://admin:L2769F81@10.15.128.6:554/cam/realmonitor?channel=1&subtype=1"
```

## 5. Giải thích các thông số Log

- `[rtsp_client] Sent SPS/PPS from SDP to decoder`: Đã trích xuất thành công thông số video, VDEC đã sẵn sàng.
- `[rtsp_client] received 100 packets...`: Đang nhận dữ liệu video tốt.
- `[main] Received 100 NALs`: Dữ liệu đã được ghép mảnh và gửi vào bộ não AI.
- `[stats] FPS: 23.5`: Tốc độ xử lý của NPU (Rất nhanh).
- `[main] DETECTED 1 faces!`: AI đã tìm thấy khuôn mặt.
- `--> Phát hiện 1 khuôn mặt! Bật màn hình...`: Lệnh WAKE đã được gửi thành công.

---

**Lưu ý bảo mật:** Luôn giữ kín Safety Code của camera trong URL RTSP.
