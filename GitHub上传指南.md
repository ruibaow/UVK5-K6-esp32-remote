# GitHub 网页版上传指南（不用装任何软件，全程浏览器）

这份教程**全程在网页完成**：不装 Git、不用命令行、不用 GitHub Desktop。只要一个浏览器。
要上传的内容就是 `06_GitHub开源包` 文件夹里的东西（约 **75 个文件 / 8MB 以内**），已按隐私和体积精简过，GitHub 网页**一批就能传完**。

---

## 先记住两条网页上传的规矩

1. **一次最多 100 个文件**——本包 75 个，一批搞定，不用分批。
2. **拖文件夹会保留目录结构**——直接把 `firmware/`、`docs/` 这些文件夹拖进上传框，GitHub 会自动建成同名目录，不用手动一个个建。但**别把最外层的 `06_GitHub开源包` 整个拖进去**，否则仓库里会多套一层 `06_GitHub开源包/`；要拖的是**它里面**的内容。

---

## 第 1 步：注册 / 登录 GitHub

1. 打开 https://github.com 。
2. 有账号点右上角 **Sign in** 登录；没有点 **Sign up**，用邮箱注册并去邮箱完成验证。
3. 想好你的用户名（比如 `BI4IXO`）——它会成为仓库地址的一部分。

---

## 第 2 步：创建一个空仓库

1. 登录后，点右上角 **+** → **New repository**。
2. 按下面填：
   - **Repository name**：`uvk5-k6-k1-esp32-remote`（体现 K5/K6/K1 全系都支持；可自取，只能用小写字母、数字、连字符 `-`）。
   - **Description**（可选，直接复制）：
     `UV-K5/K6/K1 remote control via ESP32-S3 + ES8388 WebUI (CAT firmware required)`
   - 选 **Public**（公开）。
3. **三个勾都不要勾**："Add a README file"、"Add .gitignore"、"Choose a license"——我们要传本地已有的，保持空仓库最省事，不会冲突。
4. 点 **Create repository**。

建好后页面会显示 "Quick setup" 提示和一段 "…or create a new repository on the command line"。**不用管命令行**，往下看会有一个链接 **"uploading an existing file"**（上传已有文件）——点它。这就是网页上传入口。
（也可以点页面上的绿色 **Add file** 按钮 → **Upload files**，效果一样。）

---

## 第 3 步：上传文件（核心）

点进 "uploading an existing file" 后是一个上传页，操作很简单：

### 3.1 选中要传的东西

在文件管理器里打开 `06_GitHub开源包` 文件夹，你会看到这些内容：

```
.gitignore          LICENSE             NOTICE.md
README.md           GitHub上传指南.md    上传前检查清单.md
docs/               firmware/           firmware_source/
radio_firmware/     third_party_licenses/
```

**把它们全选**（在这个文件夹里按 `Ctrl+A`），然后**整体拖**到网页上的虚线上传框里；或者点上传框里的 **"choose your files"**，在弹出的窗口里全选。

- 拖进去后，网页下方会列出文件清单，并显示"XX files selected"之类。**确认是 75 个左右**。
- 检查清单里应该能看到 `firmware/xxx.bin`、`docs/xxx` 这种带目录前缀的路径——说明结构对了。

> **注意 `.gitignore` 是隐藏文件**：如果按 `Ctrl+A` 没选到它（Windows 默认不显示隐藏文件），去文件管理器点"查看 → 显示 → 隐藏的项目"把它显示出来再选，或上传后按 3.4 补建。少这一个文件不影响固件运行，但以后 `.pio/` 之类临时文件可能被误传进去。

### 3.2 等上传完成

- 大文件主要是 `firmware/` 下三个 1.5MB 的 `.bin` 和 `docs/` 下 794KB 的教程 docx，总共 8MB 左右，很快。
- 网页会逐个显示上传进度，全部变成已上传状态即可。**别中途关页面**。

### 3.3 写提交说明并提交

- 拉到页面最下方，有个 **Commit changes** 区域：
  - 第一行标题填：`UV-K5/K6/K1 ESP32 remote controller v1.67 (jitter/gain fix)`
  - 第二行描述可留空。
- 选 **Commit directly to the main branch**（直接提交到 main）。
- 点绿色按钮 **Commit changes**。

提交后会自动跳回仓库主页，文件就都在了。

### 3.4 如果漏传了 / 以后要补文件

仓库主页点绿色 **Add file** 按钮 → **Upload files** → 再拖文件进去 → 同样写说明 → **Commit changes**。
只改一个文件的文字：进到该文件点右上角铅笔图标（Edit），改完拖到页面底部 Commit。

---

## 第 4 步：验证上传成功

刷新仓库主页，确认：

1. 下方 README 区域自动渲染出首页——能看到 **Designed by BI4IXO**、机型支持说明（K5/K6/K1）、功能列表。
2. 文件列表里有这 5 个目录：`docs`、`firmware`、`firmware_source`、`radio_firmware`、`third_party_licenses`。
3. 点 **LICENSE** 显示 MIT 全文。
4. 点进 `firmware/` 能看到三个 `.bin`（v1.67-JITTERGAIN ★ + 两个 v1.66 历史版）；点进 `radio_firmware/Dondji_K1_V3/` 能看到 K1 的 CAT 注入固件。
5. 仓库地址是 `https://github.com/<你的用户名>/uvk5-k6-k1-esp32-remote`。

看到这些就成功了，可以把这个链接分享给别人。

---

## 常见问题

| 现象 | 原因 / 解决 |
|---|---|
| 上传后仓库里多了个 `06_GitHub开源包/` 文件夹 | 把最外层文件夹整个拖进去了。删掉它：进该文件夹 → 全选内容 → 剪切回仓库根；或在网页上逐个删后重传里面的内容。 |
| 拖进去后文件数不对 / 明显少文件 | 隐藏文件（`.gitignore`）没选全，或一次拖太多。用 Add file → Upload files 补传。 |
| 提示某文件超过 100MB | 本包最大 1.5MB，不该遇到。真遇到说明选错文件夹了。 |
| 提交后 README 没显示成首页 | 确认根目录有 `README.md`（不是 `06_GitHub开源包/README.md`）。路径错就是套了一层目录。 |
| 想改成私有 / 改名 | 仓库页面 **Settings** → General，最下方 Danger Zone 可改仓库名或 Change visibility。 |

---

## 关于精简掉的文件（心里有数即可）

为了让网页一批传完，已从上传包移除两类文件，**不影响使用**：

- **ArduinoJson / SpeexDSP 源码副本**（原在 `firmware_source/lib/`，共 173 个文件）：S3 编译时由 `platformio.ini` 的 `lib_deps` 联网自动拉取；SpeexDSP 早已从项目移除。README / NOTICE 已写明"首次编译需联网、仓库刻意不含 lib 副本"。
- **某台电台的 EEPROM 校准备份**：隐私数据，不该公开。

如果你以后想把源码做成完全离线可编译，可以再把 ArduinoJson 副本放回 `firmware_source/lib/ArduinoJson/`（备份在发布包根目录 `_移除的第三方库备份_20261212/`），但那样文件数会超过 100，网页就得分批或改用本地 Git 上传。

---

## 最后确认：许可证

- 本项目代码 **MIT**（`LICENSE`）。
- 第三方：ESPAsyncWebServer / AsyncTCP = LGPL-3.0，ArduinoJson = MIT，Dondji = Apache-2.0，losehu / egzumer / F4HWN / esptool = GPL-3.0。
- 已写入 `NOTICE.md`，许可证原文在 `third_party_licenses/`。**保留别人的版权声明和许可证文件，是遵守开源协议的最低要求**。
