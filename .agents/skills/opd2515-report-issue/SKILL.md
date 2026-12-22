---
name: opd2515-report-issue
description: Collect sanitized on-scene diagnostics (including Before/Action/After repro delta capture, build/.pins state, and live tablet logs), supplement structured trigger steps, run local self-triage and GitHub duplicate search, audit for privacy/proprietary leaks, and submit or prefill a GitHub issue for OPPO Pad Mini (OPD2515) macOS only after explicit user confirmation.
---

# OPD2515 AI Agent 一键问题上报 Skill (`opd2515-report-issue`)

当你协助用户排查并向 `GuangYiDing/OPPO-Pad-Mini-macOS-Release` 上报 OPPO Pad Mini (`OPD2515`) 问题时，严格遵循本 Skill 的 5 步标准流程与安全红线。

## 硬安全红线（不可违背）

1. **100% 只读采集，绝不写盘**：严禁执行任何 `fastboot flash`、`erase`、`format`、`sgdisk` 或修改分区操作。
2. **绝不静默提交到 GitHub**：必须先展示拟提交标题、标签、查重结果、自诊结果与脱敏后正文预览，**征得用户明确确认后**才可加 `--confirm` 调用 `gh` 提交，或打开浏览器预填页。
3. **脱敏与合规门禁不可绕过**：严禁禁用脱敏或绕过 `privacy_audit_passed` 检查；严禁上传任何专有二进制固件（`.mbn`/`.elf`/`.bin`/`.ko`/`.ipsw`/`.gpuaddon`/`.trustcache`）或 `/tmp/opd-rime-logs`。
4. **事实与猜测物理隔离**：脚本采集的日志和计数器属于原始事实；你自己的初步推断只能放进 `--ai-note` 参数，并显式标明「尚未经维护者证实」，严禁把猜测当成定论。

---

## 标准 5 步执行流程

### 第 1 步：根据问题类型选择最佳采集模式

优先调用 `scripts/report_issue.py --json`（纯 Python 标准库，零依赖，默认 `dry-run` 绝不会自动发帖）：

- **场景 A：已进桌面、可现场复现的交互 / App / 外设 / 画面 / 网络问题（强烈推荐 `--repro` 增量录制）**：
  ```bash
  python3 scripts/report_issue.py \
    --repro \
    --topic <auto|gpu|wifi|bluetooth|usb|audio|touch|power|crash> \
    --json
  ```
  - 脚本会自动发现 USB-C ECM IPv6 SSH（或平板本机 `--local`）并在 `T0` 打点，提示用户在平板上复现一次触发操作，完成后按回车在 `T1` 截取精确增量 `klog-delta.log`、`repro-diff.txt`、新增 `.ips` 崩溃与 `[T0, T1]` 系统日志。
  - 若需非交互等待（例如定时等待 15 秒让用户操作），可传 `--repro-wait 15`。

- **场景 B：问题刚刚发生完（如刚崩溃、卡死、重启后回到桌面或串口在线）**：
  ```bash
  python3 scripts/report_issue.py --topic auto --json
  ```
  - 仅卡在启动 / Panic 阶段且无 SSH 时，加 `--serial-only --watch 5`。

- **场景 C：本地构建 / `build_and_audit.sh` / `.pins` 校验 / GitHub Actions 失败**：
  ```bash
  python3 scripts/report_issue.py \
    --build-env \
    --topic build \
    --build-log /path/to/failed-build.log \
    --json
  ```
  - 仅采集只读仓库状态、子模块 commit、`out/*.meta.json` 及 `.pins` SHA-256 对比（绝不读取专有固件内容）。

- **场景 D：用户已用平板 `OPDTouchControl` 导出桌面 `opd2515-diag-*.zip`**：
  ```bash
  python3 scripts/report_issue.py --bundle /path/to/opd2515-diag-*.zip --json
  ```

### 第 2 步：极简补齐“固件版本/槽位与触发操作”（只问机器不知道的信息）

读取上一步返回的 JSON：
- 机器已自动提取 `build_info`、机型、通道、`triage_findings`、崩溃进程与日志，**不要重复向用户询问这些信息**。
- **重要（跨 ColorOS 固件差异必采）**：不同 ColorOS 整包 / OTA 会覆盖高通子系统固件（WPSS/蓝牙/ADSP/GPU/VPU），A/B 槽位也会影响 UFS 分区固件读取。若本次为纯 macOS SSH / 串口 / 本地构建采集（无法自动读到 Android 属性），**必须确认并补齐原厂 ColorOS 完整版本号（如 `OPD2515_16.0.8.310(CN01)` / `OPD2515_16.0.10.500(CN01)`）、Android A/B 槽位（`_a` / `_b`，`ro.boot.slot_suffix`）及 macOS 启动槽位（`RAM boot` / `ESP active` / `next`）**。
- 检查 `missing_fields`（`trigger_steps`、`actual`、`frequency`）：若用户在开场描述里尚未说明，用**最多 1 轮简洁问题**向用户补齐：
  1. **原厂 ColorOS 固件版本与槽位**（若未自动采集到：ColorOS 版本号 + Android `_a`/`_b` 槽位 + macOS 启动槽位）？
  2. **具体触发步骤**（点了什么、打开了哪个 App 及版本号、连接了什么外设/充电头/路由器频段）？
  3. **复现频率**（每次必现 `always` / 偶发 `intermittent` / 仅一次 `once`）？
  4. **预期 vs 实际现象**（黑屏/白屏/卡死/无声/掉流等）？

收集齐后，用 `--bundle <上一步生成的 zip>` 传入结构化参数重新渲染最终草稿（不会重复采集平板；请把 ColorOS 版本与槽位一并写入 `--device-spec`）：
```bash
python3 scripts/report_issue.py \
  --bundle <bundle_zip> \
  --title "<简明标题>" \
  --stage <A|B|C|D|E> \
  --topic <topic> \
  --device-spec "OPD2515 12GB/512GB · ColorOS OPD2515_16.0.8.310(CN01) · Android _a · ESP active" \
  --trigger-step "步骤 1..." \
  --trigger-step "步骤 2..." \
  --frequency <always|intermittent|once> \
  --expected "<预期行为>" \
  --actual "<实际现象>" \
  --ai-note "<可选：基于日志的初步观察，写明待维护者确认>" \
  --ai-agent "<当前 AI 工具与模型名>" \
  --out-dir <same_out_dir> \
  --json
```

### 第 3 步：本地自诊与 GitHub 查重（避免无效或重复 Issue）

检查返回的 JSON 字段：
- 若 `suppress_new_issue == true`（例如 `abl_fastboot` 误进原厂 ABL Fastboot）或命中明确的配置缺漏（如缺少 `vpu40_1v.mbn` 导致硬解失败）：**先向用户展示自救修复步骤**，仅当按建议处理后仍复现时再建 Issue。
- 检查 `duplicate_candidates` 与 `suggest_comment_on`：
  - 若存在高度相似的 **OPEN** Issue `#N`：主动建议用户改为 **追加评论到 `#N`**（`--submit gh --comment-on N`）补充不同机型/日志现场，避免新建重复 Issue。
  - 若存在相似的 **CLOSED** Issue `#M`：先向用户说明原问题已在何版本修复，确认用户是否在最新代码上仍复现回归。

### 第 4 步：核验隐私门禁并向用户展示提交预览

1. 确认 `privacy_audit_passed == true`（若为 `false`，说明具体 `privacy_violations` 并先清理，严禁强行提交）。
2. 向用户展示简洁预览：
   - **提交目标**：新建 Issue 或追加评论到 `#N`
   - **标题 / 阶段 / 子系统 / ColorOS 版本与槽位 / 是否 `dirty-build`**
   - **触发步骤与已内联的现场日志清单**（`draft_md` 路径与字数）
   - **可选附件方式**：默认内联核心现场日志 + 本地 `.zip`（如需将脱敏纯文本上传 Secret Gist，可明确询问是否开启 `--attach-gist`）
3. **等待用户明确回复“确认提交”**。

### 第 5 步：按用户环境选择通道执行提交

- **通道 A（本机已安装并登录 `gh` CLI，推荐）**：
  ```bash
  # 新建 Issue（或加 --comment-on <N> 追加到已有 Issue；按需加 --attach-gist）
  python3 scripts/report_issue.py --bundle <bundle_zip> ... --submit gh --confirm --json
  ```
- **通道 B（无 `gh` CLI 或未登录，零依赖全平台兼容）**：
  ```bash
  python3 scripts/report_issue.py --bundle <bundle_zip> ... --submit web --open --json
  ```
  自动在浏览器打开预填好 `bug_report.yml` 表单的 GitHub 页面、将完整 Markdown 正文复制到剪贴板，并在访达中高亮 `opd2515-diag-*.zip` 供用户一键拖入提交。

提交完成后，向用户返回最终 Issue URL（或预填页提示）以及本地脱敏包路径。
