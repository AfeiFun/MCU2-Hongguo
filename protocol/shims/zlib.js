import { Buffer } from 'buffer/';

export const gzipSync = data => Buffer.from(Native.gzip(Buffer.from(data).toString('base64')), 'base64');

export const gunzipSync = (data, { maxOutputLength = 4 * 1024 * 1024 } = {}) => {
  const limit = Math.min(8 * 1024 * 1024, Math.max(1, Number(maxOutputLength) || 4 * 1024 * 1024));
  const input = Buffer.from(data);
  return Buffer.from(Native.gunzip(input.toString('base64'), limit), 'base64');
};

export default { gzipSync, gunzipSync };
