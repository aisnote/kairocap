# 演示与测试工具

在没有真实桌面的机器上（例如已断开的远程桌面会话）也能验证「成片」效果。

## make_demo.py：生成模拟录屏

用网页做一个模拟的设置界面（4K，无鼠标），再按 ScreenCap 的记录格式生成鼠标轨迹、点击、打字、控件矩形和 `video_index.csv`。
流程：点侧栏 → 点输入框并打字 → 打开开关 → 4 秒静止空闲 → 点导出并等待 6 秒 → 点弹窗 OK → 鼠标移去「结束」按钮。

```bat
python tools\demo\make_demo.py demo_out
cd demo_out\mock
kairoframe render -o ..\session_demo\video\rec_0001.mp4 --quality standard
cd ..\..
build\screencap.exe polish demo_out\session_demo
```

成片在 `demo_out\session_demo\polished.mp4`。预期结果：21.5 秒剪成约 11.8 秒，剪掉 1 段、加速 1 段、2 个放大镜头。

## serve.py：带拖动支持的静态文件服务器

```bat
python tools\demo\serve.py <目录> [端口] [监听地址]
```

默认只监听 127.0.0.1。要让内网其他机器访问，就把监听地址设成本机内网 IP（例如 `192.168.68.52`）。
支持 HTTP Range 请求，浏览器里的视频可以拖动进度。
