// simulcast 下行选档纯逻辑（simulcast-design.md §4.2）：
//   streamType: "auto" | "0" | "1" | "2"（auto = 最高层起，mediasoup 内置
//   BWE 自动升降；固定档 N = preferred 上限 N，带宽不足仍会被压低）。
// 纯函数无状态，供订阅创建与公共选档接口共用。

import { SignalingError } from './handler.js';

// 档位表（与 xrtc 上行档位一致，见 xrtc_native/docs/simulcast-design.md §1）。
export const LAYER_RESOLUTIONS = [
  { width: 320, height: 180 },   // spatial 0
  { width: 640, height: 360 },   // spatial 1
  { width: 1280, height: 720 },  // spatial 2
];

export const MAX_SPATIAL_LAYER = LAYER_RESOLUTIONS.length - 1; // 2

// 每层典型码率（kbps，xrtc simulcast 三档经验值），downlinkAdapt.js 的
// BWE 门控依据：某层「舒适线」= LAYER_BITRATES_KBPS[layer]。
export const LAYER_BITRATES_KBPS = [250, 700, 1800]; // spatial 0/1/2

// 解析订阅档位：缺省/未指定 = auto；"0"/"1"/"2"（或规范化后的数字 0/1/2）
// = 固定档；其余报错。
export function parseStreamType(value) {
  if (value === undefined || value === null || value === 'auto') {
    return 'auto';
  }
  if (value === '0' || value === '1' || value === '2' ||
      value === 0 || value === 1 || value === 2) {
    return Number(value);
  }
  throw new SignalingError(
    `streamType must be "auto" | "0" | "1" | "2", got ${JSON.stringify(value)}`);
}

// 合成 setPreferredLayers 的 spatialLayer。preferred 是上限语义：
// auto = 不限制（由 BWE 决定），固定档 N = 上限 N。
// 注：早期版本有「窗口尺寸 cap」（小窗压档），已按使用反馈移除——
// 档位只反映用户选择，不与显示窗口大小绑定。
export function resolvePreferredLayers({ streamType = 'auto' } = {}) {
  const type = parseStreamType(streamType);
  const spatialLayer = type === 'auto' ? MAX_SPATIAL_LAYER : type;
  return { spatialLayer };
}
