# xrtc_sfu 信令接口

Web 和 C++ 客户端使用完全相同的 SDP 信令。每端发布使用一个 PC，全部订阅共享一个接收 PC；新增订阅通过追加 m-line 完成重协商。

WebSocket 地址：`ws://<服务器>:28000/ws`。报文均为 UTF-8 JSON 文本。连接后先调用 `join`，关闭 WebSocket 即退出房间。单条报文最大 64 KB，每连接最多 30 个请求/秒。

## 报文结构

请求：

```json
{
  "id": 1,
  "method": "listPeers",
  "data": {}
}
```

| 字段 | 类型 | 说明 |
|---|---|---|
| `id` | number/string | 请求 ID，同一连接内不要重复 |
| `method` | string | 信令名称 |
| `data` | object | 请求参数，无参数时传 `{}` |

成功响应：

```json
{ "id": 1, "ok": true, "data": {} }
```

失败响应：

```json
{ "id": 1, "ok": false, "error": "unauthorized" }
```

| 字段 | 类型 | 说明 |
|---|---|---|
| `id` | number/string/null | 对应的请求 ID |
| `ok` | boolean | 是否成功 |
| `data` | object | 成功响应数据 |
| `error` | string | 失败原因 |

---

# 一、服务端接口

由客户端调用，服务端处理并返回响应。下文“响应”均指成功响应中的 `data`。

## 1. join

加入房间，每个连接只能调用一次。

请求参数：

| 参数 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `roomId` | string | 是 | 房间 ID |
| `displayName` | string | 是 | 显示名，最多保留 64 个字符 |
| `token` | string | 视配置 | 鉴权 token，本地调试默认为 `xrtc` |

```json
{
  "id": 1,
  "method": "join",
  "data": {
    "roomId": "test",
    "displayName": "user1",
    "token": "xrtc"
  }
}
```

响应字段：

| 字段 | 类型 | 说明 |
|---|---|---|
| `peerId` | string | 服务端分配的成员 ID |
| `roomId` | string | 已加入的房间 ID |
| `name` | string | 服务端最终采用的显示名 |
| `role` | string | `pub`：仅发布；`sub`：仅订阅；`pubsub`：发布和订阅 |
| `producers` | ProducerInfo[] | 房间内已有的其他成员媒体流，结构见附录 |
| `dataProducers` | DataProducerInfo[] | 房间内已有的其他成员数据通道（已就绪），结构见附录 |

## 2. listPeers

查询房间成员，可在 `join` 后调用。

请求参数：无。

```json
{ "id": 2, "method": "listPeers", "data": {} }
```

响应字段：

| 字段 | 类型 | 说明 |
|---|---|---|
| `peers` | array | 房间成员列表 |

成员字段：

| 字段 | 类型 | 说明 |
|---|---|---|
| `peerId` | string | 成员 ID |
| `name` | string | 显示名 |
| `producers` | array | 已发布流；元素包含 `producerId`、`kind`、`source`、`layers`、`layerLabels` |
| `dataProducers` | array | 已就绪的数据通道；元素包含 `dataProducerId`、`label`、`protocol` |
| `transportCount` | number | 该成员的 transport 数量 |

## 3. getProducers

获取当前可订阅的媒体流，不包含调用者自己的流。客户端可用它补充查询 `join` 之后房间已有的流。

请求参数：无。

```json
{ "id": 3, "method": "getProducers", "data": {} }
```

响应字段：

| 字段 | 类型 | 说明 |
|---|---|---|
| `producers` | ProducerInfo[] | 可订阅的媒体流，结构见附录 |
| `dataProducers` | DataProducerInfo[] | 可订阅的数据通道，结构见附录 |

## 4. publish

通过 SDP 发布音频、视频或音视频。首次发布创建一个发送 PC，后续重复 `publish`
在同一发送 PC 上追加、替换或移除 m-line。服务端按 mid 对齐 producer：新增 m-line
创建 producer，消失的 m-line 关闭 producer，SSRC 不变的旧轨保持，SSRC 改变时重建。

请求参数：

| 参数 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `sdpOffer` | string | 是 | 客户端生成的完整 SDP offer |
| `videoLayers` | string[] | 否 | 视频档位标签，如 `["180p","360p","720p"]` |

```json
{
  "id": 3,
  "method": "publish",
  "data": {
    "sdpOffer": "v=0\r\n..."
  }
}
```

响应字段：

| 字段 | 类型 | 说明 |
|---|---|---|
| `sdpAnswer` | string | 服务端生成的 SDP answer |
| `producers` | array | 已创建的 producer 列表 |
| `transportId` | string | 发布 transport ID |

`producers` 元素包含 `id`、`kind` 和 `mid`；`mid` 用于客户端把响应中的
producer 映射到本地 transceiver。

客户端收到响应后，将 `sdpAnswer` 设为远端描述。统一使用 Opus 和 H.264 constrained-baseline。

## 5. closeProducer

关闭当前成员自己的一路发布流。

请求参数：

| 参数 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `producerId` | string | 是 | `publish` 返回的 producer ID |

```json
{
  "id": 4,
  "method": "closeProducer",
  "data": { "producerId": "producer-id" }
}
```

响应：其他 producer 仍存在时为 `{}`；最后一个 producer 关闭时为
`{ "resetPublish": true }`，客户端销毁发送 PC。若仍有其他轨，客户端可移除对应
transceiver 后再次调用 `publish`，完成发送端重协商。

## 6. subscribe

开始订阅一路 producer。所有 consumer 共用一个接收 PC 和 transport，同一客户端必须串行执行 `subscribe/subscribeAnswer`，前一轮完成后再发起下一轮。

请求参数：

| 参数 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `producerId` | string | 是 | 要订阅的 producer ID |
| `streamType` | string/number | 否 | 初始档位：`auto`、`0`、`1`、`2`，默认 `auto` |

```json
{
  "id": 5,
  "method": "subscribe",
  "data": {
    "producerId": "producer-id",
    "streamType": "auto"
  }
}
```

响应字段：

| 字段 | 类型 | 说明 |
|---|---|---|
| `sessionId` | string | 本轮订阅协商 ID，30 秒内有效 |
| `mid` | string | 新 consumer 的稳定 m-line 标识 |
| `sdpOffer` | string | 共享接收 PC 的完整 SDP offer，包含已有流和本次新增流 |
| `kind` | string | `audio` 或 `video` |
| `producerId` | string | 对应的 producer ID |

客户端将 `sdpOffer` 设为远端描述，创建 answer 后调用 `subscribeAnswer`。

## 7. subscribeAnswer

返回 SDP answer，完成新增或关流重协商。新增订阅只恢复本次 consumer；关流协商保留其他 consumer。关流重协商的响应为 `{}`，新增订阅响应包含 `consumerId`。

请求参数：

| 参数 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `sessionId` | string | 是 | `subscribe` 返回的会话 ID |
| `sdpAnswer` | string | 是 | 客户端 SDP answer，DTLS `setup` 必须为 `active` |

```json
{
  "id": 6,
  "method": "subscribeAnswer",
  "data": {
    "sessionId": "sub-1",
    "sdpAnswer": "v=0\r\n..."
  }
}
```

响应字段：

| 字段 | 类型 | 说明 |
|---|---|---|
| `consumerId` | string | 已建立的 consumer ID |
| `kind` | string | `audio` 或 `video` |

## 8. setStreamType

修改订阅的视频档位或优先级，所有客户端统一通过 `consumerId` 定位订阅。

请求参数：

| 参数 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `consumerId` | string | 是 | `subscribeAnswer` 返回的 consumer ID |
| `streamType` | string/number | 否 | `auto`、`0`、`1`、`2` |
| `priority` | number | 否 | `1`：普通；`2`：优先分配带宽 |

```json
{
  "id": 7,
  "method": "setStreamType",
  "data": {
    "consumerId": "consumer-id",
    "streamType": "1",
    "priority": 2
  }
}
```

响应：视频改档时为 `{ "spatialLayer": 1 }`，其他情况为 `{}`。

## 9. closeConsumer

主动取消一路订阅并立即触发关流重协商。关闭槽位变为 inactive，后续同 kind 订阅可复用该 mid；最后一个 consumer 关闭时回收接收 transport。

请求参数：

| 参数 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `consumerId` | string | 是 | `subscribeAnswer` 返回的 consumer ID |

```json
{
  "id": 8,
  "method": "closeConsumer",
  "data": { "consumerId": "consumer-id" }
}
```

响应：仍有其他 consumer 时返回 `sessionId + sdpOffer`，客户端处理后调用
`subscribeAnswer`；最后一个 consumer 关闭时返回 `{ "resetReceive": true }`。
如果已有协商 pending，返回 `{ "pending": true }`，客户端先删除本地订阅，
等待后续 `renegotiate` 通知。

## 10. resetReceive

接收协商失败或接收 PC failed 时，客户端调用本接口清空服务端接收状态，再重新
订阅仍需观看的 producer。请求参数为 `{}`，响应为 `{}`。

```json
{ "id": 10, "method": "resetReceive", "data": {} }
```

该接口关闭本端全部 consumer 和接收 transport、清空 mid 槽位并取消 pending
协商。客户端必须同时销毁旧接收 PC，然后根据本地期望订阅列表重新执行
`subscribe/subscribeAnswer`。

## 11. resetPublish

发送协商失败或发送 PC failed 时，客户端调用本接口清空全部发布状态，再重新
创建发送 PC 和 producer。请求参数为 `{}`，响应为 `{}`。

```json
{ "id": 11, "method": "resetPublish", "data": {} }
```

该接口关闭本端全部 producer（含 dataProducer）和发布 transport。已有订阅和共享接收 PC 不受影响。

## 12. publishData

在当前活跃的音视频发布 transport 上创建一条数据通道（mediasoup `DataProducer`）。**前置条件**：本端已完成至少一路音视频 `publish`（v1 不支持纯 DC 发布；关闭最后一路音视频会连带回收该 transport 上的全部 dataProducer）。

mediasoup 不实现 RFC 8832 DCEP 带内协商，所有经 SFU 的 DataChannel 均走带外信令 + `negotiated: true`。

请求参数：

| 参数 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `label` | string | 是 | 通道标签（≤256 字符） |
| `protocol` | string | 否 | 子协议名，默认空串 |
| `ordered` | boolean | 否 | 是否保序，默认 `true` |
| `maxRetransmits` | number | 否 | 仅 `ordered=false` 时生效，与 `maxPacketLifeTime` 互斥（xrtc 发布端 v1 不支持 PR-SCTP） |
| `maxPacketLifeTime` | number | 否 | 仅 `ordered=false` 时生效（ms），与 `maxRetransmits` 互斥 |

```json
{
  "id": 12,
  "method": "publishData",
  "data": { "label": "chat", "protocol": "", "ordered": true }
}
```

响应字段：

| 字段 | 类型 | 说明 |
|---|---|---|
| `dataProducerId` | string | 新建 dataProducer ID |
| `streamId` | number | 服务端分配的偶数 SCTP streamId（单调递增，单 peer 上限 150 条，超限返 507） |
| `sctpPort` | number | SCTP 端口（5000） |
| `maxMessageSize` | number | 单条消息上限（262144 字节） |

客户端用 `streamId` 创建本地 `negotiated: true` DataChannel：
- 若发送 PC 尚无 `m=application`（首条 DC）：生成含 `m=application` 的新 Offer 并再次调用 `publish` 完成重协商；服务端在二次 `publish` 成功后才广播 `newDataProducer`（30 秒超时或失败则自动回滚）。
- 若发送 PC 已有 `m=application`：无需 SDP 交换，服务端立即广播 `newDataProducer`。

## 13. subscribeData

在共享接收 transport 上订阅远端 `dataProducer`（支持纯 DC 订阅；transport 不存在则自动创建）。

请求参数：

| 参数 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `dataProducerId` | string | 是 | 要订阅的 dataProducer ID |

```json
{
  "id": 13,
  "method": "subscribeData",
  "data": { "dataProducerId": "dp-id" }
}
```

响应字段：

| 字段 | 类型 | 说明 |
|---|---|---|
| `dataConsumerId` | string | 新建 dataConsumer ID |
| `streamId` | number | 服务端为接收 transport 分配的唯一 SCTP streamId（上限 300 条，超限返 507） |
| `label` | string | 通道标签 |
| `protocol` | string | 子协议名 |
| `ordered` | boolean | 是否保序 |
| `sessionId` | string | 仅接收 PC 首次加入 `m=application` 时返回；遇 pending 重协商返 409 |
| `sdpOffer` | string | 仅首次加入 `m=application` 时返回；客户端回 `subscribeAnswer` 完成协商 |

后续订阅同一 transport 上的其他 `dataProducer` 时不触发 SDP 交换（无 `sessionId`/`sdpOffer`，不受 409 约束）。订阅端 DataChannel 为只读（双向通信需双方各自 `publishData`）。

## 14. closeDataProducer

关闭本端发布的一条 `dataProducer`，不触发 SDP 交换，向房间广播 `dataProducerClosed`。

请求参数：`{ "dataProducerId": "dp-id" }`；响应：`{}`。

## 15. closeDataConsumer

关闭本端订阅的一条 `dataConsumer`，不触发 SDP 交换；若关闭后接收侧既无活跃音视频槽位也无任何 `dataConsumer`，服务端回收接收 transport 并返回 `{ "resetReceive": true }`。

请求参数：`{ "dataConsumerId": "dc-id" }`；响应：`{}` 或 `{ "resetReceive": true }`。

---

# 二、客户端接口

由服务端主动发送，客户端监听并处理。通知没有 `id`，不需要回复响应。

## 1. newProducer

其他成员发布了一路新媒体流。客户端可根据 `producerId` 调用 `subscribe`。

```json
{
  "event": "newProducer",
  "data": {
    "peerId": "peer-2",
    "name": "user2",
    "producerId": "producer-id",
    "kind": "video",
    "source": "sdp",
    "layers": 1,
    "layerLabels": ["720p"]
  }
}
```

`data` 使用附录中的 ProducerInfo 结构。

## 2. producerClosed

一路媒体流已关闭。客户端应停止并释放对应的本地 consumer。

```json
{
  "event": "producerClosed",
  "data": {
    "producerId": "producer-id",
    "peerId": "peer-2",
    "kind": "video"
  }
}
```

| 参数 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `producerId` | string | 是 | 已关闭的 producer ID |
| `peerId` | string | 否 | 发布者 ID，房间广播时存在 |
| `kind` | string | 否 | `audio` 或 `video`，房间广播时存在 |
| `sessionId` | string | 否 | 关流协商 ID；存在时必须处理 `sdpOffer` 并调用 `subscribeAnswer` |
| `sdpOffer` | string | 否 | 关流后的完整接收 PC Offer |
| `resetReceive` | boolean | 否 | `true` 表示最后一路已关闭，销毁接收 PC |

## 3. layersChange

订阅视频的实际空间层或时间层发生变化。

```json
{
  "event": "layersChange",
  "data": {
    "producerId": "producer-id",
    "consumerId": "consumer-id",
    "spatialLayer": 1,
    "temporalLayer": 0
  }
}
```

| 参数 | 类型 | 说明 |
|---|---|---|
| `producerId` | string | 对应的 producer ID |
| `consumerId` | string | 对应的 consumer ID |
| `spatialLayer` | number/null | 当前空间层：0=180p、1=360p、2=720p |
| `temporalLayer` | number/null | 当前时间层；没有可用层时可能为 `null` |

## 4. routerClosed

mediasoup worker 或 Router 关闭，当前房间失效。客户端应停止会议并清理本地资源。

```json
{
  "event": "routerClosed",
  "data": { "roomId": "test" }
}
```

## 5. renegotiate

前一轮协商期间又发生关流时，SFU 在当前 Answer 完成后发送此通知。客户端必须
将它加入接收 PC 串行协商队列，处理后调用 `subscribeAnswer`。

```json
{
  "event": "renegotiate",
  "data": {
    "sessionId": "sub-4",
    "sdpOffer": "v=0\r\n..."
  }
}
```

`data` 也可能为 `{ "resetReceive": true }`，表示空接收 transport 已回收，
客户端销毁旧接收 PC，下一次订阅重新建立 ICE/DTLS。

## 6. producerDemand

按需推流状态通知：服务端跟踪每路 `producer` 的活跃订阅者数量，在 `0 → 1` 时立即通知发布端开启发流，在 `1 → 0` 经过防抖窗口（默认 5 秒，可通过环境变量 `MS_DEMAND_IDLE_MS` 调整）后通知发布端待机停发媒体包（保持发送 PC / ICE / DTLS 不断开）。

```json
{
  "event": "producerDemand",
  "data": {
    "producerId": "producer-id",
    "active": true,
    "consumers": 1
  }
}
```

| 参数 | 类型 | 说明 |
|---|---|---|
| `producerId` | string | 发布者自己的 producer ID |
| `active` | boolean | `true`：有订阅者观看，恢复发送媒体并产关键帧；`false`：无订阅者，停止发送 RTP 媒体包 |
| `consumers` | number | 当前该 producer 的活跃订阅者数量 |

发布端在 `publish` 成功后默认进入待机态（不发媒体包），收到 `active: true` 后恢复发流；Web 端通过 `sender.replaceTrack(track / null)` 切换，C++ 端（`demo_mediasoup` / `demo_ipc`）通过门控 `WriteFrame` 并在恢复时请求 IDR 关键帧。

## 7. newDataProducer

其他成员发布了一条已就绪的数据通道（发布者本人除外）。客户端可根据 `dataProducerId` 调用 `subscribeData`。

```json
{
  "event": "newDataProducer",
  "data": {
    "peerId": "peer-2",
    "name": "user2",
    "dataProducerId": "dp-id",
    "label": "chat",
    "protocol": ""
  }
}
```

## 8. dataProducerClosed

一条数据通道已关闭（主动关闭、发布端断线或最后一路 av 关闭级联）。客户端应关闭本地对应的 DataChannel，无 SDP 交换；若载荷含 `resetReceive: true`，销毁接收 PC。

```json
{
  "event": "dataProducerClosed",
  "data": {
    "dataProducerId": "dp-id",
    "peerId": "peer-2"
  }
}
```

---

# 附录：公共数据结构

## ProducerInfo

| 字段 | 类型 | 说明 |
|---|---|---|
| `peerId` | string | 发布者成员 ID |
| `name` | string | 发布者显示名 |
| `producerId` | string | 媒体流 ID |
| `kind` | string | `audio` 或 `video` |
| `source` | string | 统一为 `sdp` |
| `layers` | number | 可用空间层数量 |
| `layerLabels` | string[] | 各层标签，如 `["180p","360p","720p"]` |

## DataProducerInfo

| 字段 | 类型 | 说明 |
|---|---|---|
| `peerId` | string | 发布者成员 ID |
| `name` | string | 发布者显示名 |
| `dataProducerId` | string | 数据通道 ID |
| `label` | string | 通道标签 |
| `protocol` | string | 子协议名 |

## streamType

| 值 | 含义 |
|---|---|
| `auto` | 服务端根据网络状况自动选层 |
| `0` | 最高允许使用 180p |
| `1` | 最高允许使用 360p |
| `2` | 最高允许使用 720p |

固定档位是上限，带宽不足时仍可能降到更低层。

## 基本通话流程

```text
连接 WebSocket
→ join
→ publish（需要发布时）
→ [可选 DC 发布] publishData → CreateDataChannel(negotiated, streamId) → [首条 DC] 二次 publish
→ 处理 join.producers / newProducer → subscribe → subscribeAnswer
→ [可选 DC 订阅] 处理 join.dataProducers / newDataProducer → subscribeData → [首次含 sdpOffer 时] subscribeAnswer → CreateDataChannel(negotiated, streamId)
→ producerClosed / closeConsumer / renegotiate 触发关流协商
→ dataProducerClosed / closeDataConsumer 关闭本地 DC（无 SDP；仅接收侧清空时 resetReceive）
→ 对关流 Offer 再次调用 subscribeAnswer；resetReceive 时销毁接收 PC
→ 关闭 WebSocket 离房
```
