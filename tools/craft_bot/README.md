# 星结卡自动制作脚本（图像识别）

按 X 打开制作界面 → 选「精美的星结卡」→ MAX → 点「开始生产」4 次（每次间隔 2 秒）→ ESC 退出。

## 依赖

```powershell
pip install opencv-python mss pyautogui numpy
```

## 用法

```powershell
cd C:\Users\Li\Documents\deepseek-harness\default-workspace\craft_bot

# 先探测：只识别不点击
python craft_bot.py --probe

# 正常制作一次
python craft_bot.py

# 供 Kibo 调用
python craft_bot.py --once --result result.txt
```

## 怎么区分「精美」和「奇特」

两张卡的图标一模一样，脚本靠右侧材料区区分：

- **精美**：材料里多一个**石头**（灰色石头+金色条）图标；
- **奇特**：没有这个石头。

所以流程是：先看当前选中的卡有没有石头；没有就按格子从右往左逐张点，点完检查右侧石头图标，出现即选中「精美」。

## 模板

`templates/`：

| 文件 | 用途 |
|---|---|
| `card.png` | 星结卡图标（精美/奇特共用） |
| `stone.png` | 精美卡多出来的石头材料 |
| `max.png` | 数量条上的 MAX 按钮 |
| `start.png` | 开始生产按钮（国服文字） |

「开始生产」还有**深色长条形状识别**兜底，不依赖文字，所以日服也能点。

## 注意

- 游戏 16:9 任意分辨率，脚本会归一到 1920×1080 再匹配；
- 游戏是管理员权限时，脚本也要管理员启动；
- X 键如果被游戏过滤（和 P 一样），脚本会依次尝试虚拟键、扫描码、SendInput 扫描码；
- 如果卡在哪一步，跑 `--debug`，截图在 `steps\` 里。
