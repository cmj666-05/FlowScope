#!/usr/bin/env python3
"""Small, localhost-only FlowScope release publisher. Python 3.11, no database."""
import base64
import cgi
import datetime as dt
import hashlib
import hmac
import html
from http import cookies
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import re
import secrets
import shutil
import struct
import threading
import time
import urllib.parse

ROOT = Path(os.environ.get('FLOWSCOPE_ROOT', '/var/www/flowscope'))
STATE = Path(os.environ.get('FLOWSCOPE_STATE', '/var/lib/flowscope-admin'))
AUTH = json.loads(Path(os.environ.get('FLOWSCOPE_AUTH', '/etc/flowscope-admin/auth.json')).read_text())
SECRET = bytes.fromhex(AUTH['session_key'])
ORIGIN = 'https://flow.cmjjj.com'
MAX_BYTES = 95 * 1024 * 1024
LOCK = threading.Lock()
FAILURES = {}
SESSION_SECONDS = 8 * 3600

STYLE = '''
:root{font-family:Segoe UI,Microsoft YaHei,system-ui,sans-serif;color:#183248;background:#f3f6fa;font-size:15px}
*{box-sizing:border-box}body{margin:0}main{max-width:1000px;margin:0 auto;padding:52px 24px 40px}
header{display:flex;justify-content:space-between;align-items:center;margin-bottom:32px}h1{font-size:27px;margin:0 0 6px;font-weight:650;letter-spacing:-.5px}
.brand{display:flex;gap:14px;align-items:center}.mark{display:grid;place-items:center;background:#0c6adf;color:white;border-radius:14px;width:50px;height:50px;font-size:28px}
.sub,.muted{color:#66788a}section{background:white;border:1px solid #e0e6ed;border-radius:16px;padding:28px;margin-bottom:20px;box-shadow:0 4px 20px #17334d04}
.login{max-width:460px;margin:8vh auto}.row{display:grid;grid-template-columns:1fr 1fr;gap:20px}h2{font-size:18px;margin:0 0 20px}label{display:block;font-weight:600;margin:18px 0 7px}
input,textarea{font:inherit;width:100%;padding:11px 13px;border:1px solid #c9d3df;border-radius:8px;background:#fff;color:#183248}input:focus,textarea:focus{outline:2px solid #99c6ff;outline-offset:1px}textarea{resize:vertical;min-height:140px;line-height:1.65}
button{font:inherit;font-weight:600;cursor:pointer;border:0;border-radius:8px;padding:11px 20px;background:#0868d7;color:#fff}button:hover{background:#0758b6}button:disabled{opacity:.55;cursor:wait}.secondary{background:#e9eef5;color:#26415d}.secondary:hover{background:#dfe7f1}
.foot{display:flex;align-items:center;gap:20px;margin-top:24px}.error{color:#a4262c}.ok{color:#08764a}.status{white-space:pre-wrap;line-height:1.6;margin-top:16px}a{color:#0868d7;text-decoration:none}a:hover{text-decoration:underline}code{font-family:Consolas,monospace;word-break:break-all;font-size:13px}
.tag{display:inline-block;font-size:12px;background:#e7f3ee;color:#08764a;padding:4px 10px;border-radius:20px}.drop{padding:22px;background:#f7faff;border:1px dashed #afc5df;border-radius:10px}progress{width:100%;height:8px;margin-top:16px;accent-color:#0868d7}small{display:block;margin-top:7px;color:#66788a;line-height:1.6}@media(max-width:600px){main{padding:28px 16px}.row{grid-template-columns:1fr;gap:0}section{padding:22px}header{gap:12px}.sub{font-size:13px}.foot{flex-wrap:wrap}}
'''

def page(content, script=''):
    return ('<!doctype html><html lang="zh-CN"><head><meta charset="utf-8">'
            '<meta name="viewport" content="width=device-width,initial-scale=1">'
            '<title>FlowScope · 版本发布</title><style>' + STYLE + '</style></head><body><main>'
            '<header><div class="brand"><div class="mark">↗</div><div><h1>FlowScope</h1>'
            '<div class="sub">版本发布与更新管理</div></div></div>'
            '<a href="/flowscope/" target="_blank" rel="noopener">下载页面 ↗</a></header>'
            + content + '</main>' + ('<script>' + script + '</script>' if script else '') + '</body></html>').encode()

def signature(data):
    return hmac.new(SECRET, data.encode(), hashlib.sha256).hexdigest()

def write_atomic(path, data):
    tmp = path.with_name('.incoming-' + secrets.token_hex(12))
    try:
        with tmp.open('xb') as f:
            f.write(data)
            f.flush()
            os.fsync(f.fileno())
        os.chmod(tmp, 0o644)
        os.replace(tmp, path)
    finally:
        tmp.unlink(missing_ok=True)

def read_control():
    path = STATE / 'releases.json'
    return json.loads(path.read_text(encoding='utf-8')) if path.exists() else {'withdrawn': {}, 'events': []}

def encode_json(value):
    return (json.dumps(value, ensure_ascii=False, indent=2) + '\n').encode('utf-8')

def release_file(manifest):
    version = manifest.get('version', '')
    if not re.fullmatch(r'\d+\.\d+\.\d+(?:-[A-Za-z0-9.-]+)?', version):
        raise ValueError('历史版本号不合法')
    return ROOT / f'FlowScope-v{version}.exe'

def release_records():
    # Import existing private manifest backups without changing them.
    records = {}
    for path in sorted((STATE / 'history').glob('*-latest.json')):
        manifest = json.loads(path.read_text(encoding='utf-8'))
        release_file(manifest)
        records[manifest['version']] = manifest
    current = json.loads((ROOT / 'latest.json').read_text(encoding='utf-8'))
    records[current['version']] = current
    return records, current

def history_view():
    records, current = release_records()
    control = read_control()
    releases = []
    for version, manifest in reversed(list(records.items())):
        file = release_file(manifest)
        available = file.is_file()
        status = 'current' if version == current['version'] else ('withdrawn' if version in control['withdrawn'] else 'history')
        releases.append({**manifest, 'status': status, 'available': available,
                         'bytes': file.stat().st_size if available else 0,
                         'withdrawn_at': control['withdrawn'].get(version)})
    return {'current_version': current['version'], 'releases': releases, 'events': control['events'][-100:][::-1]}

def landing_page(manifest):
    filename = release_file(manifest).name
    return ('<!doctype html><html lang="zh-CN"><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>FlowScope 下载</title><style>'
            + STYLE + '</style><main><h1>' + html.escape(manifest['name'])
            + '</h1><section><p>发布日期：' + html.escape(manifest['published_at'])
            + '</p><pre style="white-space:pre-wrap;font:inherit">' + html.escape(manifest['notes'])
            + '</pre><a href="' + filename + '">下载安装包</a> · <a href="latest.json">更新清单</a></section></main></html>').encode()

def commit_release(manifest, control, *, sha256):
    manifest = {**manifest, 'sha256': sha256}
    # latest.json is the client-visible commit point; keep recovery bytes for all files.
    paths = [ROOT / 'index.html', STATE / 'releases.json', ROOT / 'latest.json']
    before = {p: p.read_bytes() if p.exists() else None for p in paths}
    history = STATE / 'history'
    history.mkdir(exist_ok=True)
    write_atomic(history / (str(time.time_ns()) + '-latest.json'), before[ROOT / 'latest.json'])
    data = [landing_page(manifest), encode_json(control), encode_json(manifest)]
    changed = []
    try:
        for path, body in zip(paths, data):
            write_atomic(path, body)
            changed.append(path)
    except Exception:
        for path in reversed(changed):
            if before[path] is None:
                path.unlink(missing_ok=True)
            else:
                write_atomic(path, before[path])
        raise

def change_release(action, version, expected):
    records, current = release_records()
    if expected != current['version']:
        return 409, {'error': '当前版本已变化，请刷新历史记录后重试'}
    if version not in records:
        return 404, {'error': '历史版本不存在'}
    control = read_control()
    selected = current
    stamp = dt.datetime.now(dt.timezone.utc).isoformat()
    if action == 'withdraw':
        if version in control['withdrawn']:
            return 409, {'error': '该版本已撤回'}
        if version == current['version']:
            candidates = [m for v, m in records.items()
                          if v != version and v not in control['withdrawn'] and release_file(m).is_file()]
            if not candidates:
                return 409, {'error': '没有可恢复的历史安装包，不能撤回最后一个可用版本'}
            selected = candidates[-1]
        control['withdrawn'][version] = stamp
    else:
        selected = records[version]
        if not release_file(selected).is_file():
            return 409, {'error': '该历史版本的安装包不存在，无法恢复发布'}
        if version == current['version']:
            return 409, {'error': '该版本已经是当前版本'}
        control['withdrawn'].pop(version, None)
    control['events'].append({'action': action, 'version': version, 'from_version': current['version'],
                              'current_version': selected['version'], 'at': stamp})
    # Legacy manifests may predate sha256. Never silently replace a known digest.
    with release_file(selected).open('rb') as package:
        sha256 = hashlib.file_digest(package, 'sha256').hexdigest()
    if 'sha256' in selected and selected['sha256'] != sha256:
        return 409, {'error': '安装包 SHA-256 与发布记录不一致，已中止操作'}
    commit_release(selected, control, sha256=sha256)
    return 200, {'ok': True, 'current_version': selected['version'], 'version': version,
                 'message': ('已撤回版本 ' + version if action == 'withdraw' else '已恢复发布版本 ' + version)
                            + '，当前更新源版本为 ' + selected['version']}

class Handler(BaseHTTPRequestHandler):
    server_version = 'FlowScope'
    def setup(self):
        super().setup()
        self.connection.settimeout(180)

    def log_message(self, fmt, *args):
        # Paths only; never log form contents, cookies, passwords or tokens.
        print(self.address_string(), fmt % args, flush=True)

    def send(self, status, body, content_type='application/json; charset=utf-8', cookie=None):
        if isinstance(body, dict):
            body = json.dumps(body, ensure_ascii=False).encode()
        self.send_response(status)
        self.send_header('Content-Type', content_type)
        self.send_header('Content-Length', str(len(body)))
        self.send_header('Cache-Control', 'no-store')
        self.send_header('X-Content-Type-Options', 'nosniff')
        self.send_header('X-Frame-Options', 'DENY')
        self.send_header('Referrer-Policy', 'same-origin')
        self.send_header('Content-Security-Policy', "default-src 'none'; style-src 'unsafe-inline'; script-src 'unsafe-inline'; connect-src 'self'; form-action 'self'; frame-ancestors 'none'; base-uri 'none'")
        if cookie:
            self.send_header('Set-Cookie', cookie)
        self.end_headers()
        self.wfile.write(body)

    def session(self):
        try:
            jar = cookies.SimpleCookie(self.headers.get('Cookie', ''))
            token = jar['flowscope_session'].value
            data, sig = token.rsplit('.', 1)
            expiry, nonce = data.split('.', 1)
            if int(expiry) > time.time() and int(expiry) <= time.time() + SESSION_SECONDS + 60 and hmac.compare_digest(sig, signature(data)):
                return token
        except (KeyError, ValueError, cookies.CookieError):
            pass
        return None

    def csrf(self, token):
        return signature('csrf:' + token)

    def do_GET(self):
        path = urllib.parse.urlsplit(self.path).path
        if path == '/admin/history':
            if not self.session():
                return self.send(401, {'error': '请先登录'})
            with LOCK:
                return self.send(200, history_view())
        if path not in ('/', '/admin/'):
            return self.send(404, {'error': '页面不存在'})
        token = self.session()
        if not token:
            body = '''<section class="login"><h2>登录发布中心</h2><p class="muted">输入管理密码，上传安装包并发布新版本。</p>
<form id="login"><label for="password">管理密码</label><input id="password" type="password" name="password" required autofocus autocomplete="current-password" maxlength="256">
<div class="foot"><button id="loginbutton">登录</button><span class="muted">仅用于版本管理</span></div></form><div id="message" class="status" role="status"></div></section>'''
            script = '''document.querySelector('#login').onsubmit=async e=>{e.preventDefault();let b=document.querySelector('#loginbutton'),m=document.querySelector('#message');b.disabled=true;m.textContent='正在登录…';try{let r=await fetch('/admin/login',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:new URLSearchParams(new FormData(e.target))});let j=await r.json();if(!r.ok)throw Error(j.error);location.reload()}catch(x){m.textContent=x.message;m.className='status error';b.disabled=false}};'''
            return self.send(200, page(body, script), 'text/html; charset=utf-8')
        latest = json.loads((ROOT / 'latest.json').read_text(encoding='utf-8'))
        esc = lambda value: html.escape(str(value), quote=True)
        today = dt.datetime.now(dt.timezone(dt.timedelta(hours=8))).date().isoformat()
        body = f'''<section><div style="display:flex;justify-content:space-between;gap:20px"><div><span class="tag">当前清单</span><h2 style="margin:12px 0 4px">{esc(latest['name'])}</h2><p class="muted" style="margin:0">发布于 {esc(latest['published_at'])}</p></div><button id="logout" class="secondary">退出登录</button></div>
<small>客户端更新源：<a href="/flowscope/latest.json"><code>{ORIGIN}/flowscope/latest.json</code></a></small></section>
<section><h2>发布新版本</h2><form id="publish"><div class="row"><div><label for="version">版本号</label><input id="version" name="version" value="{esc(latest['version'])}" required pattern="[0-9]+\\.[0-9]+\\.[0-9]+(-[A-Za-z0-9.-]+)?" placeholder="例如 1.3.1"></div><div><label for="published_at">发布日期</label><input id="published_at" name="published_at" type="date" value="{today}" required></div></div>
<label for="notes">更新说明</label><textarea id="notes" name="notes" required maxlength="12000">{esc(latest['notes'])}</textarea><label for="file">Windows 安装包</label><div class="drop"><input id="file" name="file" type="file" accept=".exe" required><small>选择 .exe 文件，最大 95 MiB。已撤回版本可上传修正版并替换原包；替换前自动备份。其他已有版本请先撤回。</small></div>
<div class="foot"><button id="publishbutton">上传并发布</button><span class="muted">上传完成并校验后，客户端即可检测到新版本</span></div><progress id="progress" value="0" max="100" hidden></progress><div id="message" class="status" role="status"></div></form></section>'''
        body += '''<section><h2>更新历史记录</h2><p class="muted">撤回当前版本会将更新清单和下载页恢复到上一可用版本；安装包保留。已安装新版的客户端不会自动降级。</p>
<button id="refreshhistory" type="button" class="secondary">刷新记录</button><div id="historymessage" class="status" role="status"></div><div id="historylist" aria-live="polite"></div>
<details style="margin-top:24px"><summary>发布与撤回操作记录</summary><div id="eventlist"></div></details></section>'''
        script = 'const csrf=' + json.dumps(self.csrf(token)) + ';' + '''
document.querySelector('#logout').onclick=async()=>{await fetch('/admin/logout',{method:'POST',headers:{'X-CSRF-Token':csrf}});location.reload()};
document.querySelector('#publish').onsubmit=e=>{e.preventDefault();let f=e.target,b=document.querySelector('#publishbutton'),m=document.querySelector('#message'),p=document.querySelector('#progress');let file=f.file.files[0];if(!file||file.size>95*1024*1024){m.textContent='请选择不超过 95 MiB 的 .exe 文件';m.className='status error';return}b.disabled=true;p.hidden=false;p.value=0;m.className='status';m.textContent='正在上传，请保持页面打开…';let x=new XMLHttpRequest();x.open('POST','/admin/publish');x.setRequestHeader('X-CSRF-Token',csrf);x.upload.onprogress=e=>{if(e.lengthComputable){p.value=e.loaded/e.total*100;m.textContent=p.value>=100?'上传完成，正在校验并发布…':'正在上传 '+Math.round(p.value)+'%'}};x.onload=()=>{b.disabled=false;try{let j=JSON.parse(x.responseText);if(x.status!==200)throw Error(j.error||'发布失败');m.className='status ok';m.textContent=(j.replaced?'已替换原包并重新发布：':'发布成功：')+j.name+'\\n文件 SHA-256：'+j.sha256+'\\n客户端更新清单已更新。';setTimeout(()=>location.reload(),3500)}catch(e){m.className='status error';m.textContent=e.message}};x.onerror=()=>{b.disabled=false;m.className='status error';m.textContent='连接中断，请检查网络后重试。'};x.send(new FormData(f));};'''
        script += '''
let historyCurrent='',historyBusy=false;
const node=(tag,text,cls)=>{let el=document.createElement(tag);if(text!==undefined)el.textContent=text;if(cls)el.className=cls;return el};
async function loadHistory(){let msg=document.querySelector('#historymessage');try{let r=await fetch('/admin/history',{cache:'no-store'}),j=await r.json();if(!r.ok)throw Error(j.error);historyCurrent=j.current_version;let list=document.querySelector('#historylist');list.replaceChildren();for(let release of j.releases){let card=node('article');card.style.cssText='border-top:1px solid #e0e6ed;padding:20px 0';card.append(node('h3',release.name+' · '+({current:'当前版本',history:'历史版本',withdrawn:'已撤回'}[release.status])));card.append(node('p','发布日期：'+release.published_at+' · '+(release.available?(release.bytes/1024/1024).toFixed(2)+' MiB':'安装包缺失'),'muted'));let notes=node('p',release.notes);notes.style.whiteSpace='pre-wrap';card.append(notes);let controls=node('div',undefined,'foot');if(release.available){let link=node('a','下载安装包');link.href='/flowscope/FlowScope-v'+encodeURIComponent(release.version)+'.exe';controls.append(link)}let actions=release.status==='current'?['withdraw']:release.status==='withdrawn'?['restore']:['restore','withdraw'];for(let action of actions){let button=node('button',action==='withdraw'?'撤回更新':release.status==='withdrawn'?'恢复原包发布':'设为当前版本',action==='withdraw'?'secondary':'');button.type='button';button.disabled=historyBusy||(action==='restore'&&!release.available);button.onclick=()=>changeRelease(action,release.version);controls.append(button)}if(release.status==='withdrawn'){let edit=node('button','上传修正版');edit.type='button';edit.onclick=()=>{let form=document.querySelector('#publish');form.version.value=release.version;form.notes.value=release.notes;form.scrollIntoView({behavior:'smooth'});document.querySelector('#file').focus()};controls.append(edit)}card.append(controls);list.append(card)}let events=document.querySelector('#eventlist');events.replaceChildren();if(!j.events.length)events.append(node('p','已有版本已从历史备份导入；新增操作会记录在这里。','muted'));for(let event of j.events)events.append(node('p',new Date(event.at).toLocaleString('zh-CN')+' · '+(event.replaced?'替换并发布':({publish:'发布',withdraw:'撤回',restore:'恢复发布'}[event.action]||event.action))+' '+event.version+' → 当前 '+event.current_version));}catch(e){msg.textContent=e.message;msg.className='status error'}}
async function changeRelease(action,version){if(historyBusy)return;let prompt=action==='withdraw'?'确认撤回 '+version+'？撤回当前版本会恢复上一可用版本，安装包保留。':'确认将 '+version+' 恢复为当前更新版本？';if(!confirm(prompt))return;historyBusy=true;document.querySelectorAll('#historylist button').forEach(b=>b.disabled=true);let msg=document.querySelector('#historymessage');msg.textContent='正在处理…';try{let r=await fetch('/admin/'+action,{method:'POST',headers:{'Content-Type':'application/json','X-CSRF-Token':csrf},body:JSON.stringify({version,expected_current:historyCurrent})}),j=await r.json();if(!r.ok)throw Error(j.error);msg.textContent=j.message;msg.className='status ok';setTimeout(()=>location.reload(),1800)}catch(e){msg.textContent=e.message;msg.className='status error'}finally{historyBusy=false;await loadHistory()}}
document.querySelector('#refreshhistory').onclick=loadHistory;loadHistory();'''
        self.send(200, page(body, script), 'text/html; charset=utf-8')

    def do_POST(self):
        if self.headers.get('X-Forwarded-Proto') != 'https':
            return self.send(426, {'error': '请通过 HTTPS 访问发布中心'})
        if self.headers.get('Origin') != ORIGIN:
            return self.send(403, {'error': '请求来源不合法'})
        path = urllib.parse.urlsplit(self.path).path
        try:
            length = int(self.headers.get('Content-Length', '-1'))
        except ValueError:
            length = -1
        if length < 0 or length > MAX_BYTES + 1024 * 1024:
            return self.send(413, {'error': '请求大小不合法，安装包上限为 95 MiB'})
        if path == '/admin/login':
            if length > 4096:
                return self.send(413, {'error': '登录请求过大'})
            ip = self.headers.get('X-Real-IP', self.client_address[0])
            with LOCK:
                attempts = [t for t in FAILURES.get(ip, []) if t > time.time() - 900]
                FAILURES[ip] = attempts
                if len(attempts) >= 8:
                    return self.send(429, {'error': '尝试次数过多，请 15 分钟后重试'})
            values = urllib.parse.parse_qs(self.rfile.read(length).decode('utf-8'), max_num_fields=4)
            password = values.get('password', [''])[0]
            digest = hashlib.pbkdf2_hmac('sha256', password.encode(), bytes.fromhex(AUTH['salt']), AUTH['iterations']).hex()
            if not hmac.compare_digest(digest, AUTH['password_hash']):
                with LOCK:
                    FAILURES.setdefault(ip, []).append(time.time())
                return self.send(401, {'error': '密码不正确'})
            with LOCK:
                FAILURES.pop(ip, None)
            data = str(int(time.time()) + SESSION_SECONDS) + '.' + secrets.token_hex(24)
            token = data + '.' + signature(data)
            return self.send(200, {'ok': True}, cookie=f'flowscope_session={token}; Path=/; Max-Age={SESSION_SECONDS}; Secure; HttpOnly; SameSite=Strict')
        token = self.session()
        if not token:
            return self.send(401, {'error': '请先登录'})
        if not hmac.compare_digest(self.headers.get('X-CSRF-Token', ''), self.csrf(token)):
            return self.send(403, {'error': '登录状态已过期，请刷新页面'})
        if path == '/admin/logout':
            return self.send(200, {'ok': True}, cookie='flowscope_session=; Path=/; Max-Age=0; Secure; HttpOnly; SameSite=Strict')
        if path in ('/admin/withdraw', '/admin/restore'):
            if length > 4096:
                return self.send(413, {'error': '操作请求过大'})
            if self.headers.get('Content-Type', '').split(';')[0] != 'application/json':
                return self.send(400, {'error': '请求格式不合法'})
            try:
                values = json.loads(self.rfile.read(length))
                version, expected = values['version'], values['expected_current']
                if not isinstance(version, str) or not isinstance(expected, str):
                    raise ValueError('版本号不合法')
                with LOCK:
                    status, result = change_release(path.rsplit('/', 1)[1], version, expected)
                return self.send(status, result)
            except (KeyError, ValueError, TypeError):
                return self.send(400, {'error': '请求参数不合法，请刷新页面后重试'})
            except Exception:
                return self.send(500, {'error': '操作失败，请检查服务器存储空间后重试'})
        if path != '/admin/publish':
            return self.send(404, {'error': '接口不存在'})
        if not self.headers.get('Content-Type', '').startswith('multipart/form-data;'):
            return self.send(400, {'error': '请选择安装包文件'})
        try:
            form = cgi.FieldStorage(fp=self.rfile, headers=self.headers, environ={'REQUEST_METHOD': 'POST', 'CONTENT_TYPE': self.headers['Content-Type'], 'CONTENT_LENGTH': str(length)}, max_num_fields=8)
            def text(key, limit):
                value = form[key]
                if isinstance(value, list) or value.filename is not None or len(value.value) > limit:
                    raise ValueError('发布字段不合法')
                return value.value.strip()
            version, date, notes = text('version', 64), text('published_at', 10), text('notes', 12000)
            if not re.fullmatch(r'\d+\.\d+\.\d+(?:-[A-Za-z0-9.-]+)?', version) or not notes:
                raise ValueError('请填写正确的版本号和更新说明')
            dt.date.fromisoformat(date)
            upload = form['file']
            if isinstance(upload, list) or not upload.filename or not upload.filename.lower().endswith('.exe'):
                raise ValueError('只能上传 .exe 安装包')
            upload.file.seek(0, 2)
            size = upload.file.tell()
            if not 64 <= size <= MAX_BYTES:
                raise ValueError('安装包为空或超过 95 MiB')
            upload.file.seek(0)
            head = upload.file.read(64)
            offset = struct.unpack_from('<I', head, 60)[0]
            if head[:2] != b'MZ' or not 64 <= offset <= min(size - 4, 8 * 1024 * 1024):
                raise ValueError('文件不是有效的 Windows 可执行文件')
            upload.file.seek(offset)
            if upload.file.read(4) != b'PE\x00\x00':
                raise ValueError('安装包的 PE 文件头不正确')
            filename = f'FlowScope-v{version}.exe'
            target = ROOT / filename
            manifest = {'version': version, 'name': f'FlowScope v{version}', 'published_at': date, 'notes': notes.replace('\r\n', '\n'), 'download_url': ORIGIN + '/flowscope/' + filename, 'page_url': ORIGIN + '/flowscope/'}
            body = (json.dumps(manifest, ensure_ascii=False, indent=2) + '\n').encode()
            assert len(body) < 2 * 1024 * 1024
            tmp = ROOT / ('.incoming-' + secrets.token_hex(12))
            with LOCK:
                control = read_control()
                replacing = target.exists()
                if replacing and version not in control['withdrawn']:
                    return self.send(409, {'error': '该版本安装包已存在，请先在更新历史中撤回该版本，再上传修正版替换'})
                backup = None
                try:
                    digest = hashlib.sha256()
                    upload.file.seek(0)
                    with tmp.open('xb') as f:
                        while chunk := upload.file.read(1024 * 1024):
                            digest.update(chunk)
                            f.write(chunk)
                        f.flush()
                        os.fsync(f.fileno())
                    os.chmod(tmp, 0o644)
                    if replacing:
                        backups = STATE / 'package-backups'
                        backups.mkdir(mode=0o700, exist_ok=True)
                        backup = backups / (str(time.time_ns()) + '-' + secrets.token_hex(6) + '-' + filename)
                        shutil.copyfile(target, backup)
                        os.chmod(backup, 0o600)
                    os.replace(tmp, target)
                    try:
                        control['withdrawn'].pop(version, None)
                        control['events'].append({'action': 'publish', 'version': version,
                                                  'current_version': version, 'replaced': replacing,
                                                  'backup': backup.name if backup else None,
                                                  'at': dt.datetime.now(dt.timezone.utc).isoformat()})
                        commit_release(manifest, control, sha256=digest.hexdigest())
                    except Exception:
                        if backup:
                            shutil.copyfile(backup, tmp)
                            os.chmod(tmp, 0o644)
                            os.replace(tmp, target)
                        else:
                            target.unlink(missing_ok=True)
                        raise
                finally:
                    tmp.unlink(missing_ok=True)
            return self.send(200, {'ok': True, 'name': manifest['name'], 'download_url': manifest['download_url'], 'sha256': digest.hexdigest(), 'bytes': size, 'replaced': replacing})
        except (KeyError, ValueError, AssertionError) as e:
            return self.send(400, {'error': str(e) or '发布参数不正确'})
        except Exception:
            return self.send(500, {'error': '发布失败，请检查服务器存储空间后重试'})

if __name__ == '__main__':
    ThreadingHTTPServer(('127.0.0.1', int(os.environ.get('FLOWSCOPE_PORT', '8765'))), Handler).serve_forever()
