import { parseStreamType, resolvePreferredLayers } from './streamType.js';
import { resetAdaptState } from './downlinkAdapt.js';

export class SignalingError extends Error {
  constructor(message, code = 400) {
    super(message);
    this.code = code;
  }
}

function requireData(data, keys) {
  if (!data || typeof data !== 'object') {
    throw new SignalingError('data must be an object');
  }
  for (const key of keys) {
    if (!(key in data)) {
      throw new SignalingError(`missing field: ${key}`);
    }
  }
}

export async function handleCommonRequest({ room, peer, method, data }) {
  switch (method) {
    case 'listPeers':
      return { peers: room.snapshot() };

    case 'getProducers':
      return {
        producers: room.listRemoteProducers(peer.id),
        dataProducers: room.listRemoteDataProducers(peer.id),
      };

    case 'setStreamType': {
      requireData(data, ['consumerId']);
      const consumer = peer.consumers.get(data.consumerId);
      if (!consumer) {
        throw new SignalingError('unknown consumerId', 404);
      }
      if (data.streamType !== undefined) {
        consumer.appData.streamType = parseStreamType(data.streamType);
        resetAdaptState(consumer);
      }
      if (data.priority !== undefined) {
        const priority = Number(data.priority);
        if (priority !== 1 && priority !== 2) {
          throw new SignalingError('priority must be 1 or 2');
        }
        await consumer.setPriority(priority);
      }
      if (consumer.kind === 'video' && data.streamType !== undefined) {
        const { spatialLayer } = resolvePreferredLayers(consumer.appData);
        await consumer.setPreferredLayers({ spatialLayer });
        return { spatialLayer };
      }
      return {};
    }

    default:
      throw new SignalingError(`unknown method: ${method}`, 404);
  }
}
