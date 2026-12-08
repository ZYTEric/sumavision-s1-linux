// srun 2.0 参考实现（对照 10.11.13.8 门户 Portal.js 的算法），用于交叉验证 s1auth.c
// 用法: node srun-ref.js <token> <user> <pass> <ip> <acid>
const crypto = require('crypto');

const B64_ALPHA = "LVoJPiCN2R8G90yg+hmFHuacZ1OWMnrsSTXkYpUq/3dlbfKwv6xztjI7DeBE45QA";
const B64_STD   = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

// 与 Portal.js 的 s(str, appendLen) 一致：按 4 字节切 word（小端），appendLen 时追加原长
function s(str, appendLen) {
  const v = [];
  const words = Math.ceil(str.length / 4);
  for (let i = 0; i < words; i++) v[i] = 0;
  for (let i = 0; i < str.length; i++) {
    v[i >> 2] |= (str.charCodeAt(i) & 0xff) << (8 * (i & 3));
  }
  if (appendLen) v[words] = str.length;
  return v;
}

function jsXXTEA(str, key) {
  if (str === '') return '';
  const v = s(str, true);
  let k = s(key, false);
  if (k.length < 4) { k.length = 4; for (let i = 0; i < 4; i++) if (k[i] === undefined) k[i] = 0; }
  const n = v.length - 1;
  let z = v[n], y = v[0], sum = 0, e, m, q = 6 + 52 / (n + 1);
  const delta = 0x9E3779B9 | 0;
  while (q-- > 0) {
    sum = (sum + delta) | 0;
    e = (sum >>> 2) & 3;
    for (let p = 0; p < n; p++) {
      y = v[p + 1];
      m = ((z >>> 5) ^ (y << 2)) + (((y >>> 3) ^ (z << 4)) ^ (sum ^ y)) + (k[(p & 3) ^ e] ^ z);
      z = v[p] = (v[p] + m) | 0;
    }
    y = v[0];
    m = ((z >>> 5) ^ (y << 2)) + (((y >>> 3) ^ (z << 4)) ^ (sum ^ y)) + (k[(n & 3) ^ e] ^ z);
    z = v[n] = (v[n] + m) | 0;
  }
  const out = [];
  for (let i = 0; i < v.length; i++) {
    out.push((v[i] >>> 24) & 0xff ... 0);
  }
}

module.exports = { jsXXTEA, s, B64_ALPHA, B64_STD };
