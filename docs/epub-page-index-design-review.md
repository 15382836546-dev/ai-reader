# EPUB 预分页索引（段落流 + 预分页索引）格式设计 — 评审稿

> 状态：**仅设计，未改任何代码、未编译、未 commit。**
> 日期：2026-11-19
> 目标读者：Zter
> 目的：先评审字段清单 / 二进制布局 / 读写挂载点，拍板后再决定是否落地代码。

---

## 0. 一句话结论

把 EPUB 从"**每次翻页从头流式重排**"改造成"**首次流式解析时顺带落一份可随机访问的块流 + 页索引，续排/跳转走查表**"，是本工程内存量级下唯一能根治大章 OOM 的路。索引走**独立 sidecar 文件**，不碰现有 section `.bin`，旧固件忽略即可，零兼容风险。

---

## 1. 为什么不能直接"记住上一页那一瞬的状态"

评审前必须先讲清这个约束，否则字段清单会建在错误前提上。

续排（从第 N 页继续排版）需要恢复的流态，分三类：

| 类别 | 例子 | 能否序列化 |
|---|---|---|
| 标量 | `depth` / `skipUntilDepth` / `boldUntilDepth` / `currentPageNextY` / `xpathParagraphIndex` | ✅ 能，`writePod` |
| C++ 容器 | `inlineStyleStack` / `blockStyleStack` / `anchorData` / `pendingFootnotes` / `partWordBuffer` | ✅ 能，逐项写 |
| **Expat 内部栈** | `XML_Parser xmlParser_`（`ChapterHtmlSlimParser.h:115`）当前所处的元素嵌套 + buffer 未消费尾 | ❌ **不能**。第三方库黑盒状态，无导出 API |

第三类是死穴：即便把前两类全存下来，恢复后 Expat 仍停在文档开头，喂给它的 HTML 字节又已从中间开始 → XML 结构错乱。

**所以正确做法不是"序列化解析器"，而是"改变输入结构"**：让排版器不再消费逐字节的 XML SAX 事件，而是消费**自包含的块（block）**——每个块内部样式已展开、文本已切词，读一个块、排一页，与它在 HTML 里的位置无关。这样续排 = seek 到某个块的字节偏移，O(1) 定位，不需要任何 XML 栈。

这就是"段落流 + 预分页索引"的工程实质。

---

## 2. 现状核实（源码事实，非推测）

| 事实 | 源码位置 |
|---|---|
| section 文件格式 v36，HEADER_SIZE 36B（version + 渲染参数 + 5 个 offset） | `Section.cpp:28,56-59` |
| 页完成回调 `completePageFn(page, paragraphIndex, listItemIndex)` | `ChapterHtmlSlimParser.h:28`；`Section.cpp:390-393` |
| 每页排完立即 `page->serialize(file)` 落盘并释放 | `Section.cpp:75-95` |
| 落盘 LUT 已有三张：`fileOffset[]` / `paragraphIndex[]` / `listItemIndex[]` | `Section.cpp:571-604` |
| anchor map（string→page）已落盘 | `Section.cpp:582-593` |
| partial 只存 `bytesConsumed`/`totalBytes` 水位，无块流态 | `Section.cpp:606-610,697-703` |
| 续建从 HTML 开头 `beginParse()`，水位线越过触发同步 `buildSomeMore(8)` | `Section.cpp:416`；`EpubReaderActivity.cpp:1963,2001` |
| 序列化原语只有 `writePod`(POD 原样) / `writeString`(u32 长度+字节) | `Serialization.h:7-51` |
| xpath 反查已存在：`getPageForParagraphIndex(pIdx)` 等 | `Section.cpp:913-950` |

**关键发现**：`paragraphIndex` / `listItemIndex` / anchor map 这三样，已经是"稳定锚点"的雏形并已落盘。缺的只是**把锚点绑定到一个可续排的块偏移**，以及**让续排不从 0 开始**。

---

## 3. 文件布局（新增 sidecar，不碰现有 .bin）

每个 spine 生成两个 sidecar，与 `<spine>.bin` 同目录（`epub->getCachePath() + "/sections/"`）：

```
<N>.bin      现有 section 文件（成品页 + 5 张表），格式 v36 完全不动
<N>.bidx     新增：页索引（Page Index）     —— 轻量、定长、随机访问
<N>.bstream  新增：块流（Block Stream）     —— 变长、自包含块
```

分工：

- **`.bidx`** 回答"第 N 页在哪、这个锚点在第几页、续排从哪个块开始" → 解决跳转/书签/回看 + 定位续排点。
- **`.bstream`** 回答"从这个块能排出什么" → 解决续排不从头。

---

## 4. 字段清单

### 4.1 `<N>.bidx` 页索引

**文件头（固定 40 字节）**

| 偏移 | 字段 | 类型 | 说明 |
|---:|---|---|---|
| 0 | magic | uint32 | `'BIDX'` = 0x58444942，小端 |
| 4 | version | uint8 | 1；与 section v36 解耦，独立演进 |
| 5 | flags | uint8 | bit0=partial, bit1=hasResumePoint |
| 6 | reserved | uint16 | 0 |
| 8 | renderHash | uint32 | 渲染参数指纹（fontId/W/H/行距等），不匹配即整份失效重建 |
| 12 | pageCount | uint16 | 已索引页数（partial 时为水位） |
| 14 | blockCount | uint16 | 已落盘块数 |
| 16 | pageTableOff | uint32 | 页记录表偏移 |
| 20 | anchorTableOff | uint32 | 锚点表偏移 |
| 24 | resumePointOff | uint32 | 续排点偏移，0=无 |
| 28 | checksum | uint32 | 头 28 字节的 CRC32（`esp_rom_crc32_le`） |
| 32 | reserved2 | uint32×2 | 对齐到 40 |

**页记录 `PageIndexRecord`（定长 16 字节 × pageCount）**

| 偏移 | 字段 | 类型 | 说明 |
|---:|---|---|---|
| 0 | fileOffset | uint32 | 页在 `.bin` 里的起始偏移（复用现有 LUT 值） |
| 4 | startBlock | uint32 | 该页首元素所属块序号 |
| 8 | startParagraph | uint16 | 该页首个 `xpathParagraphIndex`（复用现有值） |
| 10 | startListItem | uint16 | 该页首个 `xpathListItemIndex`（复用现有值） |
| 12 | flags | uint16 | bit0=含图片, bit1=含脚注, bit2=块跨界 |

定长是为了 O(1) 随机读：`seek(pageTableOff + page * 16)`。

**锚点记录 `AnchorRecord`（变长，串池化）**

| 字段 | 类型 | 说明 |
|---|---|---|
| page | uint16 | 锚点落在第几页（复用现有 anchor map 值） |
| block | uint32 | 锚点所属块序号（**新增**，让跳转可直接定位块） |
| nameLen | uint16 | 锚点名长度 |
| name | uint8[] | 锚点名字节 |

**续排点 `ResumePoint`（定长 64 字节，partial 才有）**

这是"记住上一页那一瞬"的可序列化替代——存的是**块游标**，不是 XML 游标。

| 偏移 | 字段 | 类型 | 说明 |
|---:|---|---|---|
| 0 | blockIndex | uint32 | 下一个要排的块序号（续排起点） |
| 4 | blockByteOff | uint32 | 该块在 `.bstream` 的字节偏移（O(1) seek） |
| 8 | htmlByteConsumed | uint32 | 已消费 HTML 字节（仅估算总页数用，不再用于续排） |
| 12 | htmlTotalBytes | uint32 | HTML 总字节 |
| 16 | nextPageNo | uint16 | 续排产出的第一页页号 |
| 18 | wordIndexInBlock | uint16 | 块内已排到的 token 下标（块跨页时定位） |
| 20 | nextY | int16 | `currentPageNextY`（`ChapterHtmlSlimParser.h:51`） |
| 22 | lineCount | uint16 | `currentPageLineCount_`（`:52`，SD 字体封顶用） |
| 24 | depth | int16 | XML 元素深度（只作日志/校验，不用于恢复 Expat） |
| 26 | xpathParagraph | uint16 | `xpathParagraphIndex`（`:98`） |
| 28 | xpathListItem | uint16 | `xpathListItemIndex`（`:99`） |
| 30 | completedPages | uint16 | `completedPageCount`（`:94`） |
| 32 | anchorCount | uint16 | 已记录锚点数 |
| 34 | flags | uint16 | 续排标记 |
| 36 | inlineStyleStack | uint16 + N×8B | 深度栈快照（StyleStackEntry 展平，见 4.2） |
| … | pendingAnchorId | writeString | 延迟锚点 |
| … | partWordBuffer | writeString | 半截词 buffer（`:37-38`） |
| … | reserved | — | 补齐到 64B 边界 |

> 注意：这里**没有** `currentTextBlock`（ParsedText token 数组）的完整快照。取舍见 §7 风险 R2。

### 4.2 `<N>.bstream` 块流

**文件头（固定 24 字节）**

| 偏移 | 字段 | 类型 | 说明 |
|---:|---|---|---|
| 0 | magic | uint32 | `'BLK1'` = 0x314B4C42 |
| 4 | version | uint8 | 1 |
| 5 | flags | uint8 | — |
| 6 | reserved | uint16 | 0 |
| 8 | blockCount | uint32 | 块总数 |
| 12 | indexOff | uint32 | 块偏移表偏移 |
| 16 | checksum | uint32 | 头 16B CRC32 |
| 20 | reserved2 | uint32 | 0 |

**块偏移表**：`uint32 blockOffset[blockCount]`，`seek(indexOff + block * 4)` O(1) 定位。

**块记录 `BlockRecord`（变长，自包含）**

| 字段 | 类型 | 说明 | 来源 |
|---|---|---|---|
| blockType | uint8 | 0=TextBlock, 1=Image, 2=HorizontalRule, 3=Ruby | 新增枚举 |
| flags | uint8 | bit0=含锚点, bit1=RTL, bit2=脚注 | — |
| payloadLen | uint32 | 后续 payload 字节数 | — |
| anchorId | writeString | 该块锚点（可空） | `pendingAnchorId` `:96` |
| **BlockStyle** | 定长 30B | alignment(1) + margin×4(i16) + padding×4(i16) + textIndent(i16) + 5×bool(5) + pad | `BlockStyle.h:11-30` 逐字段写，**不用 writePod 整个 struct**（有 padding） |
| wordCount | uint16 | 已切词数 | `ParsedText::words` |
| word[i] | writeString | 词文本 | `ParsedText.h:16` |
| style[i] | uint8 | 该词字体样式（加粗/斜体/装饰/上下标打包） | `wordStyles` `:17` |
| contFlags[i] | uint8 | bit0=continues, bit1=noSpaceBefore, bit2=focusSuffix | `:18-20` |
| rubyCount | uint16 | 注音数 | `rubyTexts` `:21` |
| ruby[i] | uint16+writeString | 词下标 + 注音文本 | `setRubyForWordAt` |
| footnoteCount | uint16 | — | `pendingFootnotes` `:106` |
| footnote[i] | 32B+96B | FootnoteEntry 两个定长 char 数组 | `FootnoteEntry.h:6-7` |

**StyleStackEntry 展平格式（8B/条）**

`ChapterHtmlSlimParser.h:67-77` 的 10 个字段打包进 8 字节：

```
byte0: depth (int8, 钳位 -128..127)
byte1: hasBold|bold|hasItalic|italic  (bit0..3)
byte2: hasTextDecoration | textDecoration(uint8 低 2 位)
byte3: hasDirection | direction(低 1 位)
byte4: hasSup|sup|hasSub|sub
byte5..7: reserved
```

深度用 int8 足够（实际 HTML 嵌套 < 30 层，钳位仅防御）。

---

## 5. 二进制布局总览

```
<N>.bidx
┌──────────────────────────────────────────────┐
│ Header 40B  (magic/ver/flags/renderHash/...) │
├──────────────────────────────────────────────┤
│ PageIndexRecord[0]  16B  → .bin 页偏移       │
│ PageIndexRecord[1]  16B  → startBlock/锚点   │
│ ...                                          │
├──────────────────────────────────────────────┤
│ AnchorRecord[]  (page + block + name)        │
├──────────────────────────────────────────────┤
│ ResumePoint 64B  (blockIndex + blockByteOff) │
└──────────────────────────────────────────────┘

<N>.bstream
┌──────────────────────────────────────────────┐
│ Header 24B (magic/ver/blockCount/indexOff)   │
├──────────────────────────────────────────────┤
│ BlockRecord[0]  ─┐ 自包含：样式+词+注音+脚注  │
│ BlockRecord[1]   │ 排版只读块，不碰 XML       │
│ ...             ─┘                           │
├──────────────────────────────────────────────┤
│ BlockOffsetTable uint32[blockCount]          │
└──────────────────────────────────────────────┘
```

---

## 6. 读写挂载点

### 6.1 写路径（首次构建 / 续建时顺带写）

| 挂载点 | 源码位置 | 动作 |
|---|---|---|
| `startBuild()` 打开 tmp 文件后 | `Section.cpp:333-338` | 同时打开 `<N>.bidx.tmp` / `<N>.bstream.tmp`，写两文件头 |
| `completePageFn` 回调 | `Section.cpp:390-393` | 每完成一页，追加一条 `PageIndexRecord`（用 `onPageComplete` 返回的 `position`） |
| `startNewTextBlock()` 块flush前 | `ChapterHtmlSlimParser.cpp:275` | 把当前 `BlockStyle` + `ParsedText` 序列化成一个 `BlockRecord` 追加到 `.bstream`；记录块偏移 |
| `commitBuildFile()` | `Section.cpp:561-637` | 封口 `.bidx`/`.bstream`（写块偏移表、anchor 表、CRC32），rename tmp→正式 |
| `suspendBuild()` | `Section.cpp:685-722` | 在 `.bidx` 写 `ResumePoint`（当前块游标 + `nextY`/`lineCount`/xpath），partial 也能精确续排 |

### 6.2 读路径（打开 / 翻页 / 续排）

| 挂载点 | 源码位置 | 动作 |
|---|---|---|
| `loadSectionFile()` | `Section.cpp:128-206` | 额外读 `.bidx` 头，校验 magic/version/renderHash；失败则忽略 sidecar，走旧路径 |
| `loadPage()` → `loadPageAt()` | `Section.cpp:803-835` | 页偏移从 `.bin` LUT 读（不变）；锚点跳转变读 `.bidx` anchor 表 |
| `findAnchor` / `getPageForAnchor` | `Section.cpp:883-911` | 优先 `.bidx`（带 block 字段），可据此直接 seek 块 |
| `startBuild()` 续排分支 | `Section.cpp:239-423` | **核心改动**：若 `.bidx` 有 ResumePoint 且 renderHash 匹配 → 不再 `beginParse()`，而是打开 `.bstream` seek 到 `blockByteOff`，从 `wordIndexInBlock` 续排 |
| `buildSomeMore()` | `Section.cpp:425-489` | parseStep 改为"读块→排版"，OOM 闸门逻辑不变 |

### 6.3 失效与清理

| 场景 | 处理 |
|---|---|
| renderHash 不匹配（换字号/方向） | `.bidx`/`.bstream` 一并失效删除，走全量重建（与现有 section 缓存失效一致） |
| `clearCache()` | `Section.cpp:209-226` 同时删两个 sidecar |
| `abandonBuild()`（解析错误） | `Section.cpp:724-751` 删 tmp sidecar；正式 sidecar 保留（未 commit） |
| 老固件 / 新固件读旧书 | 无 sidecar → 完全走旧路径，行为不变 |

---

## 7. 风险与取舍（评审重点）

| 编号 | 风险 | 说明 | 建议 |
|---|---|---|---|
| R1 | 块流化要改 parser 主循环 | `parseStep()` 从 SAX 事件改为消费块，是中等改造（~200-300 行） | 分期：先只做 `.bidx`（低风险），`.bstream` 单独排期 |
| R2 | 块跨页时续排精度 | 一个段落可能跨多页，ResumePoint 的 `wordIndexInBlock` 只能定位到词，断行点需重算 | 可接受：重算断行是 O(块) 不是 O(全文)，且结果确定（同 renderHash） |
| R3 | 缺 `currentTextBlock` 完整快照 | 续排从块开头重排该块，若块恰是超大段落，单次峰值仍在 | 超大段落是极端少数；实测《霍乱》问题是"重排 64 页"而非"单段超大"，本方案对靶 |
| R4 | sidecar 占 SD 空间 | 块流约为 HTML 的 1.5-2 倍 | 一本 1MB 书 → ~2MB sidecar，SD 卡可接受 |
| R5 | DRAM 铁律 | 新增结构体是栈上/临时，无新增全局/静态 | 满足 `dramTotal` 不变；需 build 后核对 `.bss/.data`（本评审不动代码） |
| R6 | CRC32 校验开销 | 每次读头算 28B CRC 可忽略 | 保留，防 SD 位翻转 |

---

## 8. 分期落地建议

| 期 | 内容 | 解决什么 | 风险 |
|---|---|---|---|
| **P1** | 只加 `.bidx` 页索引 + anchor 的 block 字段 | 跳转/书签/回看走查表；为后续定位续排点打地基 | 低，不动 parser 主循环 |
| **P2** | 加 `.bstream` 块流 + parser 消费块（`parseStep` 改造） | 续排 O(1) 定位，根治从头重排 | 中，需完整回归书签/跳转/进度 |
| **P3** | ResumePoint 精化（补 `currentTextBlock` 快照） | 极端超大段落续排 | 高，按需 |

**P1 单独就能让"跳转/回看"彻底不重排**；用户当前卡住的"向前翻到第 65 页"要等 P2。

---

## 9. 待拍板问题

1. **是否接受 sidecar 方案**（两个新文件）而非扩展现有 `.bin`？——我强烈建议 sidecar，兼容风险最低。
2. **P1 / P2 一起做还是分两次？** P1 低风险可先验证，P2 才是根治。
3. **块流是否复用现有 `Page::serialize` 的元素格式**？复用则代码少但要解包 Page；不复用则需新序列化器。
4. **超大段落阈值**：超过 N 个 word 的段落是否单独落"页快照"（P3）？建议先看 P2 实测再定。
5. **本次是否只要评审、暂不落地代码**？（默认：是，等你逐条批注后再动）
