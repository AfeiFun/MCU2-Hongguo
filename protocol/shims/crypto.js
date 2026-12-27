import { Buffer } from 'buffer/';

export const randomBytes = n => Buffer.from(Native.random(n), 'base64');

export function randomUUID() {
  const b = randomBytes(16);
  b[6] = (b[6] & 0x0f) | 0x40;
  b[8] = (b[8] & 0x3f) | 0x80;
  const s = b.toString('hex');
  return `${s.slice(0, 8)}-${s.slice(8, 12)}-${s.slice(12, 16)}-${s.slice(16, 20)}-${s.slice(20)}`;
}

export function createHash(algorithm) {
  const chunks = [];
  return {
    update(data, encoding) {
      chunks.push(Buffer.isBuffer(data) ? data : Buffer.from(String(data), encoding || 'utf8'));
      return this;
    },
    digest(encoding) {
      const res = Buffer.from(Native.digest(String(algorithm), Buffer.concat(chunks).toString('base64')), 'base64');
      return encoding ? res.toString(encoding) : res;
    },
  };
}

function makeCipher(isDecrypt, algorithm, key, iv) {
  const chunks = [];
  let padding = true;
  return {
    setAutoPadding(v) { padding = Boolean(v); return this; },
    update(data, inEnc) {
      chunks.push(Buffer.isBuffer(data) ? data : Buffer.from(String(data), inEnc || 'utf8'));
      return Buffer.alloc(0);
    },
    final(outEnc) {
      const keyB64 = Buffer.from(key).toString('base64');
      const ivB64 = iv ? Buffer.from(iv).toString('base64') : '';
      const out = Buffer.from(
        Native.crypt(isDecrypt, String(algorithm), keyB64, ivB64, padding, Buffer.concat(chunks).toString('base64')),
        'base64'
      );
      return outEnc ? out.toString(outEnc) : out;
    },
  };
}

export const createCipheriv = (algorithm, key, iv) => makeCipher(false, algorithm, key, iv);
export const createDecipheriv = (algorithm, key, iv) => makeCipher(true, algorithm, key, iv);

export default {
  randomBytes,
  randomUUID,
  createHash,
  createCipheriv,
  createDecipheriv,
};
