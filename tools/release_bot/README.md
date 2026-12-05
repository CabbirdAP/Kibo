# 奇波自动放生脚本（图像识别）

不依赖 Kibo 的 Lua 接口，纯外部脚本：截游戏窗口 → OpenCV 模板匹配 → 模拟点击。
模板用的是**按钮图标/复选框**（不包含文字），所以国服、日服通用。

## 依赖

```powershell
pip install opencv-python mss pyautogui numpy
```

## 用法

先让游戏窗口可见（标题包含 `AzurPromilia`），然后：

```powershell
cd C:\Users\Li\Documents\deepseek-harness\default-workspace\release_bot

# 1) 先探测：只识别、不点击，确认模板都能匹配
python release_bot.py --probe

# 2) 正常放生一次（回车开始）
python release_bot.py

# 3) 仓库满了自动放生：监听 Kibo 日志
python release_bot.py --auto-log "C:\...\dist\Kibo\logs\kibo.log"
#    如果自动模式需要先关掉自动捕捉，再在结束时打开：
python release_bot.py --auto-log "...\kibo.log" --catch-toggle-key f8
```

`--catch-toggle-key` 填你在 Kibo 里绑定的“自动捕捉开关”热键；不填就不动捕捉。

## 流程

```
按 P 打开奇波小屋（如果已打开会跳过）
→ 放生
→ 快速选择
→ 重置（清空上次筛选）
→ 所有小屋
→ 天赋平平、略有才能（默认，可在 TALENTS 里改）
→ 确认
→ 等“确认放生”（最多 20 秒，处理拉数据卡顿）
→ 确认放生
→ 二次确认
→ ESC 退出
```

每一步都先匹配到对应图标才点击；匹配不到就中止，不会盲点确认。

## 模板

`templates/` 里是 1920×1080 客户区坐标下裁的图标：

| 文件 | 对应 |
|---|---|
| `release.png` | 放生按钮左侧图标 |
| `quickselect.png` | 快速选择按钮左侧图标 |
| `reset.png` | 重置按钮左侧 X 图标 |
| `allhouse_off.png` | “所有小屋”右侧复选框 |
| `t1.png`…`t5.png` | 五档资质右侧复选框（同一个图标） |
| `confirm_quick.png` | 快速选择“确认”左侧对勾 |
| `confirm_final.png` | 放生确认“确认”左侧对勾 |

“确认放生”是黄色按钮，用颜色识别，不依赖文字。

## 注意

- 游戏以 16:9 运行即可（任意分辨率，脚本会归一到 1920×1080 再匹配）。
- 如果游戏是**管理员权限**运行，本脚本也要用管理员权限启动，否则鼠标点击会被系统拦截。
- UI 缩放如果改过（不是默认），模板可能对不上；先跑 `--probe` 看每项分数。
- `--probe` 会把当前画面保存成 `debug_screen.png`，方便排查。
- 放生不可逆，脚本默认只勾“天赋平平 + 略有才能”；要改就在 `release_bot.py` 顶部的 `TALENTS` 里改（`t1`…`t5`）。

## 整合进 Kibo（仓库满自动放生）

`kibo_jp` 已经内置调用本脚本的开关，不需要再单独监听日志：

1. 重新编译并安装 `kibo_jp`；
2. 游戏里打开 Kibo → 捕捉页 →「自动星结捕捉」卡片；
3. 勾选 **「仓库满时自动放生（调用外部脚本）」**；
4. 在下面的输入框填命令（`{result}` 由 Kibo 替换成结果文件路径）：

```
python "C:\Users\Li\Documents\deepseek-harness\default-workspace\release_bot\release_bot.py" --once --result {result}
```

之后捕捉时如果 `checkPetBoxCanAdd()` 为 false，Kibo 会：

- 暂停捕捉状态机，状态栏显示“仓库已满，正在自动放生…”；
- 启动上面的命令，脚本按 P 开小屋、跑完放生流程；
- 脚本把 `ok`/`fail` 写进结果文件，Kibo 读取后恢复捕捉。

注意：

- 命令里的 `python` 必须能被游戏进程找到；找不到就写完整路径，例如 `C:\Python312\python.exe ...`；
- 脚本路径带空格时用英文引号包住；
- 如果启动失败，状态栏会显示错误码，脚本 1 分钟内不会重复触发；
- 放生脚本跑一次最多等 5 分钟，超时 Kibo 会强制结束并恢复捕捉。

