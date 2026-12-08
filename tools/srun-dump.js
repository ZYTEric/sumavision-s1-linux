// 与 C 版逐字节比对：node srun-dump.js <token> <user> <pass> <ip> <acid>
const crypto = require('crypto');
const A = "LVoJPiCN2R8G90yg+hmFHuacZ1OWMnrsSTXkYpUq/3dlbfKwv6xztjI7DeBE45QA";
const S = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
function s(str, ap) { const w = Math.ceil(str.length / 4), v = new Array(w).fill(0); for (let i = 0; i < str.length; i++) v[i >> 2] |= (str.charCodeAt(i) & 0xff) << (8 * (i & 3)); if (ap) v[w] = str.length; return v; }
function xxtea(str, key) {
  const v = s(str, true), k = s(key, false); while (k.length < 4) k.push(0);
  const n = v.length - 1; let z = v[n], y = v[0], sum = 0, q = Math.floor(6 + 52 / (n + 1));
  while (q-- > 0) { sum = (sum + 0x9E3779B9) | 0; const e = (sum >>> 2) & 3; let p;
    for (p = 0; p < n; p++) { y = v[p + 1]; v[p] = (v[p] + (((z >>> 5 ^ y << 2) + ((y >>> 3 ^ z << 4) ^ (sum ^ y)) + (k[(p & 3) ^ e] ^ z)) | 0)) | 0; z = v[p]; }
    y = v[0]; v[n] = (v[n] + (((z >>> 5 ^ y << 2) + ((y >>> 3 ^ z << 4) ^ (sum ^ y)) + (k[(n & 3) ^ e] ^ z)) | 0)) | 0; z = v[n]; }
  const o = []; for (let i = 0; i < v.length; i++) o.push(v[i] & 0xff, (v[i] >>> 8) & 0xff, (v[i] >>> 16) & 0xff, (v[i] >>> 24) & 0xff); return o;
}
const b64c = (b) => { const st = Buffer.from(b).toString('base64'); let o = ''; for (const c of st) { const i = S.indexOf(c); o += i >= 0 ? A[i] : c; } return o; };
const [token, user, pass, ip, acid] = process.argv.slice(2);
const hmd5 = crypto.createHmac('md5', token).update(pass).digest('hex');
const info = `{"username":"${user}","password":"${pass}","ip":"${ip}","acid":"${acid}","enc_ver":"srun_bx1"}`;
const infoParam = '{SRBX1}' + b64c(xxtea(info, token));
const chksum = crypto.createHash('sha1').update(token + user + token + hmd5 + token + acid + token + ip + token + 200 + token + 1 + token + infoParam).digest('hex');
console.log('hmd5=' + hmd5);
console.log('info=' + info);
console.log('info_param=' + infoParam);
console.log('chksum=' + chksum);
