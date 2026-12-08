// srun 登录实验器：枚举 hmd5 算法 × info.password 写法 × acid 类型
// 用法: node srun-login2.js <ip> <hmd5:cat|hmac> <pw:raw|md5> <acid:q|n>
const http = require('http');
const fs = require('fs');
const crypto = require('crypto');

const HOST = '10.11.13.8';
const AC = 2;
const B64_ALPHA = "LVoJPiCN2R8G90yg+hmFHuacZ1OWMnrsSTXkYpUq/3dlbfKwv6xztjI7DeBE45QA";
const B64_STD = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

function get(path) {
  return new Promise((res, rej) => {
    const req = http.request({ host: HOST, port: 80, path, method: 'GET', agent: false }, (r) => {
      let d = ''; r.setEncoding('utf8');
      r.on('data', (c) => (d += c));
      r.on('end', () => res(d));
    });
    req.setTimeout(8000, () => req.destroy(new Error('timeout')));
    req.on('error', rej);
    req.end();
  });
}

function s(str, appendLen) {
  const words = Math.ceil(str.length / 4);
  const v = new Array(words).fill(0);
  for (let i = 0; i < str.length; i++) v[i >> 2] |= (str.charCodeAt(i) & 0xff) << (8 * (i & 3));
  if (appendLen) v[words] = str.length;
  return v;
}
function xxtea(str, key) {
  if (str === '') return [];
  const v = s(str, true); const k = s(key, false);
  while (k.length < 4) k.push(0);
  const n = v.length - 1;
  let z = v[n], y = v[0], sum = 0;
  const delta = 0x9E3779B9 | 0;
  let q = Math.floor(6 + 52 / (n + 1));
  while (q-- > 0) {
    sum = (sum + delta) | 0;
    const e = (sum >>> 2) & 3;
    let p;
    for (p = 0; p < n; p++) {
      y = v[p + 1];
      v[p] = (v[p] + (((z >>> 5 ^ y << 2) + ((y >>> 3 ^ z << 4) ^ (sum ^ y)) + (k[(p & 3) ^ e] ^ z)) | 0)) | 0;
      z = v[p];
    }
    y = v[0];
    v[n] = (v[n] + (((z >>> 5 ^ y << 2) + ((y >>> 3 ^ z << 4) ^ (sum ^ y)) + (k[(n & 3) ^ e] ^ z)) | 0)) | 0;
    z = v[n];
  }
  const out = [];
  for (let i = 0; i < v.length; i++) out.push(v[i] & 0xff, (v[i] >>> 8) & 0xff, (v[i] >>> 16) & 0xff, (v[i] >>> 24) & 0xff);
  return out;
}
function b64custom(bytes) {
  const std = Buffer.from(bytes).toString('base64');
  let out = '';
  for (const ch of std) { const i = B64_STD.indexOf(ch); out += i >= 0 ? B64_ALPHA[i] : ch; }
  return out;
}
const md5h = (b) => crypto.createHash('md5').update(b).digest('hex');
const sha1h = (b) => crypto.createHash('sha1').update(b).digest('hex');
const hmacMd5 = (k, d) => crypto.createHmac('md5', k).update(d).digest('hex');

function envf(file) {
  const o = {};
  for (const line of fs.readFileSync(file, 'utf8').split(/\r?\n/)) {
    const m = line.match(/^\s*(?:export\s+)?([A-Za-z_][A-Za-z0-9_]*)\s*=\s*(.*)$/);
    if (m) o[m[1]] = m[2].replace(/^['"]|['"]$/g, '').trim();
  }
  return o;
}

(async () => {
  const ip = process.argv[2] || '10.40.76.232';
  const hMode = process.argv[3] || 'hmac';
  const pwMode = process.argv[4] || 'raw';
  const acidMode = process.argv[5] || 'q';
  const e = envf('D:/Project/S1/_private/campus.env');
  const user = e.CAMPUS_USER, pass = e.CAMPUS_PASS;
  if (!user || !pass) { console.log('campus.env 读取失败'); process.exit(2); }

  try { await get(`/cgi-bin/srun_portal?callback=cb&action=logout&username=${user}&ip=${ip}&ac_id=${AC}`); } catch (x) {}

  const ch = await get(`/cgi-bin/get_challenge?callback=cb&username=${user}&ip=${ip}`);
  const m = ch.match(/"challenge":"([^"]+)"/);
  if (!m) { console.log('[challenge FAIL] ' + ch.slice(0, 200)); return; }
  const token = m[1];

  const hmd5 = hMode === 'hmac' ? hmacMd5(token, pass) : md5h(pass + token);
  const pwField = pwMode === 'md5' ? '{MD5}' + hmd5 : pass;
  const acidJson = acidMode === 'n' ? String(AC) : `"${AC}"`;
  const info = `{"username":"${user}","password":"${pwField}","ip":"${ip}","acid":${acidJson},"enc_ver":"srun_bx1"}`;
  const infoParam = '{SRBX1}' + b64custom(xxtea(info, token));
  const chksum = sha1h(token + user + token + hmd5 + token + AC + token + ip + token + 200 + token + 1 + token + infoParam);

  const q = ['callback=cb', 'action=login', 'username=' + encodeURIComponent(user),
    'password=' + encodeURIComponent('{MD5}' + hmd5), 'ac_id=' + AC, 'ip=' + ip, 'n=200', 'type=1',
    'os=Windows', 'name=Windows', 'double_stack=0', 'chksum=' + chksum,
    'info=' + encodeURIComponent(infoParam)].join('&');
  const r = await get('/cgi-bin/srun_portal?' + q);
  const tag = `hmd5=${hMode} pw=${pwMode} acid=${acidMode}`;
  const err = (r.match(/"error":"([^"]*)"/) || [])[1];
  console.log(`${tag}  -> error=${err}  ${r.slice(0, 160)}`);
})().catch((x) => console.log('[ERR] ' + x.message));
