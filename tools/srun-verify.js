// 干净验证：logout -> 确认离线 -> 单次登录 -> 确认在线
// 用法: node srun-verify.js <hmd5:cat|hmac> <pw:raw|md5>
const http = require('http');
const fs = require('fs');
const crypto = require('crypto');
const HOST = '10.11.13.8', AC = 2, IP = '10.40.76.232';
const B64_ALPHA = "LVoJPiCN2R8G90yg+hmFHuacZ1OWMnrsSTXkYpUq/3dlbfKwv6xztjI7DeBE45QA";
const B64_STD = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

function get(p) {
  return new Promise((res, rej) => {
    const r = http.request({ host: HOST, port: 80, path: p, agent: false }, (s) => {
      let d = ''; s.setEncoding('utf8'); s.on('data', (c) => (d += c)); s.on('end', () => res(d));
    });
    r.setTimeout(8000, () => r.destroy(new Error('timeout')));
    r.on('error', rej); r.end();
  });
}
function s(str, ap) { const w = Math.ceil(str.length / 4), v = new Array(w).fill(0); for (let i = 0; i < str.length; i++) v[i >> 2] |= (str.charCodeAt(i) & 0xff) << (8 * (i & 3)); if (ap) v[w] = str.length; return v; }
function xxtea(str, key) {
  const v = s(str, true), k = s(key, false); while (k.length < 4) k.push(0);
  const n = v.length - 1; let z = v[n], y = v[0], sum = 0, q = Math.floor(6 + 52 / (n + 1));
  while (q-- > 0) { sum = (sum + 0x9E3779B9) | 0; const e = (sum >>> 2) & 3; let p;
    for (p = 0; p < n; p++) { y = v[p + 1]; v[p] = (v[p] + (((z >>> 5 ^ y << 2) + ((y >>> 3 ^ z << 4) ^ (sum ^ y)) + (k[(p & 3) ^ e] ^ z)) | 0)) | 0; z = v[p]; }
    y = v[0]; v[n] = (v[n] + (((z >>> 5 ^ y << 2) + ((y >>> 3 ^ z << 4) ^ (sum ^ y)) + (k[(n & 3) ^ e] ^ z)) | 0)) | 0; z = v[n]; }
  const o = []; for (let i = 0; i < v.length; i++) o.push(v[i] & 0xff, (v[i] >>> 8) & 0xff, (v[i] >>> 16) & 0xff, (v[i] >>> 24) & 0xff);
  return o;
}
function b64c(b) { const st = Buffer.from(b).toString('base64'); let o = ''; for (const c of st) { const i = B64_STD.indexOf(c); o += i >= 0 ? B64_ALPHA[i] : c; } return o; }
const md5h = (b) => crypto.createHash('md5').update(b).digest('hex');
const sha1h = (b) => crypto.createHash('sha1').update(b).digest('hex');
const hmacMd5 = (k, d) => crypto.createHmac('md5', k).update(d).digest('hex');
const envf = (f) => { const o = {}; for (const l of fs.readFileSync(f, 'utf8').split(/\r?\n/)) { const m = l.match(/^\s*(?:export\s+)?([A-Za-z_][A-Za-z0-9_]*)\s*=\s*(.*)$/); if (m) o[m[1]] = m[2].replace(/^['"]|['"]$/g, '').trim(); } return o; };

(async () => {
  const hMode = process.argv[2], pwMode = process.argv[3];
  const e = envf('D:/Project/S1/_private/campus.env'), user = e.CAMPUS_USER, pass = e.CAMPUS_PASS;
  const tag = `hmd5=${hMode} infoPw=${pwMode}`;

  let o = await get(`/cgi-bin/srun_portal?callback=cb&action=logout&username=${user}&ip=${IP}&ac_id=${AC}`);
  console.log('1) logout  -> ' + ((o.match(/"error":"([^"]*)"/) || [])[1]));
  await new Promise((r) => setTimeout(r, 1500));
  o = await get(`/cgi-bin/rad_user_info?callback=cb`);
  console.log('2) 离线确认 -> ' + ((o.match(/"error":"([^"]*)"/) || [])[1]));

  const ch = await get(`/cgi-bin/get_challenge?callback=cb&username=${user}&ip=${IP}`);
  const token = (ch.match(/"challenge":"([^"]+)"/) || [])[1];
  const hmd5 = hMode === 'hmac' ? hmacMd5(token, pass) : md5h(pass + token);
  const pw = pwMode === 'md5' ? '{MD5}' + hmd5 : pass;
  const info = `{"username":"${user}","password":"${pw}","ip":"${IP}","acid":"${AC}","enc_ver":"srun_bx1"}`;
  const infoParam = '{SRBX1}' + b64c(xxtea(info, token));
  const chksum = sha1h(token + user + token + hmd5 + token + AC + token + IP + token + 200 + token + 1 + token + infoParam);
  const q = ['callback=cb', 'action=login', 'username=' + encodeURIComponent(user), 'password=' + encodeURIComponent('{MD5}' + hmd5),
    'ac_id=' + AC, 'ip=' + IP, 'n=200', 'type=1', 'os=Windows', 'name=Windows', 'double_stack=0',
    'chksum=' + chksum, 'info=' + encodeURIComponent(infoParam)].join('&');
  const r = await get('/cgi-bin/srun_portal?' + q);
  console.log('3) login   -> ' + ((r.match(/"error":"([^"]*)"/) || [])[1]) + '  msg=' + ((r.match(/"error_msg":"([^"]*)"/) || [])[1]));

  await new Promise((x) => setTimeout(x, 2000));
  o = await get(`/cgi-bin/rad_user_info?callback=cb`);
  console.log('4) 在线确认 -> ' + ((o.match(/"error":"([^"]*)"/) || [])[1]) + ' online_ip=' + ((o.match(/"online_ip":"([^"]*)"/) || [])[1]));
  console.log('   结论: ' + tag + ' => ' + (((r.match(/"error":"([^"]*)"/) || [])[1]) === 'ok' ? '成功' : '失败'));
})().catch((x) => console.log('[ERR] ' + x.message));
