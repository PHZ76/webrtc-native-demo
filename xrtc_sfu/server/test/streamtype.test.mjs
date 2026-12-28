// streamType.js 纯函数单测：档位解析与 preferred 合成。运行：npm test。
import test from 'node:test';
import assert from 'node:assert/strict';

import {
  parseStreamType,
  resolvePreferredLayers,
  MAX_SPATIAL_LAYER,
} from '../streamType.js';

test('parseStreamType: 缺省/auto → auto，"0"/"1"/"2" → 固定档', () => {
  assert.equal(parseStreamType(undefined), 'auto');
  assert.equal(parseStreamType(null), 'auto');
  assert.equal(parseStreamType('auto'), 'auto');
  assert.equal(parseStreamType('0'), 0);
  assert.equal(parseStreamType('1'), 1);
  assert.equal(parseStreamType('2'), 2);
});

test('parseStreamType: 非法值报错', () => {
  for (const bad of ['3', '360p', '', -1, 3, true, {}]) {
    assert.throws(() => parseStreamType(bad), /streamType/);
  }
  // 规范化后的数字 0/1/2 也接受（appData 存储形态）。
  assert.equal(parseStreamType(0), 0);
  assert.equal(parseStreamType(2), 2);
});

// 注：早期版本有「窗口尺寸 cap」（resolvePreferredLayers 按窗口大小压档），
// 已按使用反馈移除——档位只反映用户选择，不与显示窗口大小绑定。
test('resolvePreferredLayers: auto = 最高档起（BWE 自动升降）', () => {
  assert.equal(resolvePreferredLayers({}).spatialLayer, MAX_SPATIAL_LAYER);
  assert.equal(resolvePreferredLayers({ streamType: 'auto' }).spatialLayer, 2);
});

test('resolvePreferredLayers: 固定档 N = 上限 N', () => {
  assert.equal(resolvePreferredLayers({ streamType: '0' }).spatialLayer, 0);
  assert.equal(resolvePreferredLayers({ streamType: '1' }).spatialLayer, 1);
  assert.equal(resolvePreferredLayers({ streamType: '2' }).spatialLayer, 2);
});
