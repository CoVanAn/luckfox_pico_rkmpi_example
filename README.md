![luckfox](https://github.com/LuckfoxTECH/luckfox-pico/assets/144299491/cec5c4a5-22b9-4a9a-abb1-704b11651e88)
# Kịch bản mẫu Luckfox Pico RKMPI
[中文](./README_CN.md)
+ Dự án này dựa trên RKMPI và Opencv-Mobile để thực hiện mã hóa và truyền luồng video (RTSP Streaming).
+ Dự án này sử dụng RKNN để thực hiện suy luận nhận diện hình ảnh bằng NPU.
+ Được phát triển dành riêng cho các dòng bo mạch Luckfox Pico phục vụ thu nhận luồng video và tính năng AI Edge Computing trên NPU.

## Các tính năng đã triển khai
### luckfox_pico_rtsp_opencv   
<img src="images/luckfox_pico_rtsp_opencv.jpg" alt="luckfox_pico_rtsp_opencv" width="300">

### luckfox_pico_rtsp_opencv_capture
<img src="images/luckfox_pico_rtsp_opencv_capture.jpg" alt="luckfox_pico_rtsp_opencv_capture" width="300">

### luckfox_pico_rtsp_retinaface   
<img src="images/luckfox_pico_rtsp_retinaface.jpg" alt="luckfox_pico_rtsp_retinaface" width="300">

### luckfox_pico_rtsp_retinaface_osd 
<img src="images/luckfox_pico_rtsp_retinaface_osd.jpg" alt="luckfox_pico_rtsp_retinaface_osd" width="300">

### luckfox_pico_rtsp_retinaface_imou (Dự án mới tích hợp)
+ **Tính năng**: Dự án này không yêu cầu camera MIPI vật lý, hệ thống tự động kết nối và kéo trực tiếp luồng video RTSP H.264 từ camera IP IMOU (hoặc các camera IP hỗ trợ RTSP) qua mạng TCP. Sử dụng bộ giải mã phần cứng **VDEC (Video Decoder)** của chip RV1106 để giải mã hình ảnh siêu tốc, sau đó đưa vào **NPU (RetinaFace 640x640)** để chạy suy luận nhận diện khuôn mặt thời gian thực đạt tốc độ ấn tượng **23-25 FPS**.
+ **Nghiệp vụ**: Khi phát hiện có người trước camera, hệ thống gửi lệnh `WAKE` kích hoạt bật sáng màn hình. Khi không thấy ai trước camera liên tục trong 5 giây, hệ thống gửi lệnh `SLEEP` để tắt màn hình, giúp tiết kiệm điện năng và bảo vệ phần cứng.

### luckfox_pico_rtsp_yolov5        
<img src="images/luckfox_pico_rtsp_yolov5.jpg" alt="luckfox_pico_rtsp_yolov5" width="300">

## Hỗ trợ nền tảng
 DỰ ÁN MẪU                     | Vi xử lý | Hệ điều hành | Cảm biến Camera hỗ trợ (MIPI) |
 ------------------------------- | --- | ---- | ------- |
 luckfox_pico_rtsp_opencv        | RV1103(cần chỉnh độ phân giải), RV1106 | buildroot | sc3336 |
 luckfox_pico_rtsp_opencv_capture| RV1103, RV1106 | buildroot | sc3336 |
 luckfox_pico_rtsp_retinaface    | RV1103, RV1106 | buildroot | sc3336 |
 luckfox_pico_rtsp_retinaface_osd| RV1103, RV1106 | buildroot | sc3336 |
 luckfox_pico_rtsp_retinaface_imou| RV1106 | buildroot | Không yêu cầu (Qua Network RTSP) |
 luckfox_pico_rtsp_yolov5        | RV1106         | buildroot | sc3336 |

+ **RV1103**：`Luckfox Pico` `Luckfox Pico Mini A` `Luckfpx Pico Miini B` `Luckfox Pico Plus`
+ **RV1106**：`Luckfox Pico Pro` `Luckfox Pico Max` `Luckfox Pico Ultra` `Luckfox Pico Ultra W` `Luckfox Pico Pi` `Luckfox Pico Pi W`

## Hướng dẫn Biên dịch

Biên dịch được thực hiện trên máy tính phát triển (Ubuntu/Linux):

+ Thiết lập biến môi trường (Environment Variables)
    ```bash
    # Biên dịch với uclibc (Khuyên dùng cho Luckfox Pico)
    export LUCKFOX_SDK_PATH=<Đường dẫn tuyệt đối tới SDK luckfox-pico>
    # Ví dụ: export LUCKFOX_SDK_PATH=/media/covanan/data/Wokr/KisGroup/Develop/luckfox-pico
    
    # Biên dịch với glibc
    export GLIBC_COMPILER=<Đường dẫn tuyệt đối tới gcc bin>/arm-linux-gnueabihf-
    ```
    **Lưu ý**: Hãy chắc chắn sử dụng đường dẫn tuyệt đối.
+ Phân quyền thực thi cho kịch bản build tự động và khởi chạy:
    ```bash
    chmod a+x ./build.sh
    ./build.sh
    ```
+ Sau khi chạy `./build.sh`, tiến hành chọn kiểu Libc của hệ thống:
    ```text
    1) uclibc
    2) glibc
    Enter your choice [1-2]: 1
    ```
+ Tiếp tục chọn dự án bạn muốn biên dịch:
    ```text
    1) luckfox_pico_rtsp_opencv
    2) luckfox_pico_rtsp_opencv_capture
    3) luckfox_pico_rtsp_retinaface
    4) luckfox_pico_rtsp_retinaface_osd
    5) luckfox_pico_rtsp_retinaface_imou
    6) luckfox_pico_rtsp_yolov5
    Enter your choice [1-6]: 5
    ```

## Hướng dẫn Vận hành & Triển khai
+ Biên dịch thành công sẽ tạo ra các thư mục cài đặt tương ứng nằm trong đường dẫn `install/uclibc/` hoặc `install/glibc/`:
    ```text
    luckfox_pico_rtsp_opencv_demo  
    luckfox_pico_rtsp_opencv_capture_demo  
    luckfox_pico_rtsp_retinaface_demo
    luckfox_pico_rtsp_retinaface_osd_demo
    luckfox_pico_rtsp_retinaface_imou_demo   # Thư mục sản phẩm của dự án IMOU
    luckfox_pico_rtsp_yolov5_demo 
    ```
+ Sao chép toàn bộ thư mục demo mong muốn lên `/root/` của bo mạch Luckfox Pico thông qua kết nối mạng (Sử dụng lệnh `scp` hoặc các phần mềm như Terminus/MobaXterm).
  *Lưu ý: Không thay đổi cấu trúc của thư mục cài đặt đầu ra.*

### Chạy các Demo cổ điển (Giải mã OpenCV / Yolov5 / RetinaFace MIPI Camera)
+ Truy cập SSH vào bo mạch Luckfox Pico, truy cập thư mục và chạy file thực thi:
    ```bash
    # Thực hiện trên bo mạch Luckfox Pico
    chmod a+x <Tên_File_Chạy>
    ./<Tên_File_Chạy>
    ```
+ Mở phần mềm VLC trên máy tính, chọn "Open Network Stream" và nhập địa chỉ mạng: `rtsp://172.32.0.93/live/0` (Thay đổi địa chỉ IP khớp với IP của bo mạch để xem luồng camera).

### Chạy Demo điều khiển màn hình thông minh IMOU (luckfox_pico_rtsp_retinaface_imou)
+ Truy cập thư mục cài đặt trên bo mạch Luckfox và thực thi kèm tham số đường dẫn RTSP của camera IMOU (Đã bao gồm tài khoản/mật khẩu):
    ```bash
    cd /root/luckfox_pico_rtsp_retinaface_imou_demo
    chmod +x luckfox_pico_rtsp_retinaface_imou
    ./luckfox_pico_rtsp_retinaface_imou "rtsp://admin:L2769F81@10.15.128.6:554/cam/realmonitor?channel=1&subtype=1"
    ```

## Các lưu ý quan trọng
+ **Giới hạn bộ nhớ CMA**: Do chương trình `luckfox_pico_rtsp_retinaface_imou` hoạt động đồng thời cả bộ giải mã cứng VDEC và suy luận mạng NPU nên bộ nhớ CMA mặc định của hệ thống (1MB) sẽ lập tức bị tràn. Trước khi chạy, bạn **bắt buộc** phải nâng phân vùng CMA lên **16MB** bằng cách chạy công cụ tự động `patch_cma.py` và khởi động lại bo mạch.
+ **Tránh xung đột Camera**: Với các demo cổ điển sử dụng camera vật lý MIPI gắn trên bo mạch, bạn cần chạy lệnh `RkLunch-stop.sh` trước khi chạy demo để dừng tiến trình hệ thống `rkicp` chiếm giữ camera. *(Lưu ý: Đối với dự án RTSP IMOU, bạn không cần chạy lệnh này vì hệ thống chỉ lấy video qua mạng internet, hoàn toàn không chiếm giữ cổng camera vật lý)*.
+ Bo mạch RV1103 có tài nguyên bộ nhớ rất nhỏ, nếu chương trình hoạt động không ổn định hãy chủ động hạ độ phân giải ghi hình của camera.
+ Do các phiên bản mới của thư viện Rockit không hỗ trợ xuất trực tiếp khung dữ liệu từ bộ phận VPSS nữa, việc chuyển đổi định dạng và hệ màu của ảnh sẽ được xử lý thay thế bằng OpenCV-mobile để đảm bảo tính tối ưu.

## Tài liệu tham khảo chi tiết
[Hướng dẫn sử dụng thư viện mẫu RKMPI chính thức](https://wiki.luckfox.com/zh/Luckfox-Pico/Luckfox-Pico-RV1106/Luckfox-Pico-Ultra-W/RKMPI-example)