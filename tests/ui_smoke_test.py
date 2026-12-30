from playwright.sync_api import sync_playwright, expect
import argparse, json, os, urllib.parse
from pathlib import Path
parser=argparse.ArgumentParser(description='Render and smoke-test PrintServer embedded UI against mocked local device responses.')
parser.add_argument('--source',type=Path,default=Path(__file__).resolve().parent.parent/'web_ui.cpp',help='firmware C++ source containing PAGE_HTML')
parser.add_argument('--browser',default=None,help='optional installed Chromium executable (default: Playwright bundled Chromium)')
parser.add_argument('--output-dir',type=Path,default=Path('ui-preview'),help='directory for mock screenshots')
args=parser.parse_args()
args.output_dir.mkdir(parents=True,exist_ok=True)
source=args.source.read_text(encoding='utf-8')
page_html=source.split('R"rawliteral(',1)[1].split(')rawliteral";',1)[0]
status={'printer':{'state':2,'ready':True,'connected':True,'mfg':'HP','mdl':'LaserJet Pro M404','cmd':'PCL,POSTSCRIPT','sern':'VNDX1234','cls':'PRINTER','statusText':'就绪','statusAge':1220,'portStatusValid':True,'testPageOk':True},'wifi':{'connected':True,'mode':'station','ssid':'Studio WiFi','ip':'192.168.1.36','rssi':-56,'rssiMin':-65,'rssiAvg':-58,'offlineMs':0,'disconnects':0,'reconnects':0,'retryMs':5000,'fallbackAp':False},'usb':{'attached':True,'vid':'03F0','pid':'0753','bcdUsb':'0200','devAddr':1,'iface':0,'ifaceClass':'07','subClass':'01','protocol':2,'epOut':'01','epIn':'82','epOutMps':64,'epInMps':64,'enumCount':1,'ipp':True,'ippIfaces':1},'job':{'active':False,'bytesReceived':0,'bytesSent':0,'bytesReturned':0,'client':'','elapsed':0},'stats':{'totalJobs':128,'totalBytes':12340567,'failedJobs':1,'txErrors':2,'rejected':0,'lastJob':'RAW · 成功','uptime':97330,'freeHeap':180000,'freePsram':6700000,'fw':'2.10.1-dev'},'queue':{'owner':0,'items':[],'capacity':4},'diagnostics':{'finish':'idle'},'ops':{'testpage':0,'usbReset':0}}
auth={'authRequired':True,'authenticated':True,'needChange':False,'user':'admin'}
ota={'configured':True,'busy':False,'state':'available','currentVersion':'2.10.1-dev','latestVersion':'2.10.1','available':True,'progress':0,'message':'已验证可用固件。'}
fail_status=False
seen=[]
def handler(route):
    path=urllib.parse.urlparse(route.request.url).path
    data=None; code=200
    if path=='/':
        route.fulfill(status=200, content_type='text/html; charset=utf-8', body=page_html);return
    if path=='/api/status':
        code=503 if fail_status else 200;data=status if not fail_status else {'error':'mock failure'}
    elif path=='/api/auth/state':data=auth
    elif path=='/api/ota/status':data=ota
    elif path=='/api/ota/install':
        seen.append((path,route.request.post_data));data={'success':True};ota.update(state='installing',busy=True,progress=42,message='正在写入固件')
    elif path=='/api/ota/check':seen.append((path,route.request.post_data));data={'success':True}
    elif path=='/api/queue/cancel':
        seen.append((path,route.request.post_data));data={'success':True};status['queue']['items']=[]
    elif path=='/api/printer/reset':
        seen.append((path,route.request.post_data));data={'success':True,'pending':True}
        status['ops'].update(usbReset=1,usbResetMsg='')
        status['printer'].update(recoveryRequired=True,recoveryActive=True,recoveryPhase='USB 重新枚举')
        status['queue']['owner']=4
    elif path=='/api/debug':data={'bootCount':1,'stageStr':'ready'}
    elif path=='/api/testpage':data={'success':False,'error':'打印通道正忙'};code=409
    elif path=='/api/auth/logout':data={'success':True};auth['authenticated']=False
    else:code=404;data={'error':'not found'}
    route.fulfill(status=code,content_type='application/json; charset=utf-8',body=json.dumps(data,ensure_ascii=False))
with sync_playwright() as p:
    browser=p.chromium.launch(executable_path=args.browser,headless=True,args=['--no-sandbox'])
    ctx=browser.new_context(viewport={'width':1440,'height':1000},device_scale_factor=1)
    ctx.route('http://printserver.test/**',handler)
    page=ctx.new_page();errors=[];page.on('pageerror',lambda e:errors.append(str(e)));page.on('dialog',lambda d:d.accept())
    page.goto('http://printserver.test/')
    expect(page.locator('#hero-title')).to_have_text('打印连接已就绪')
    expect(page.locator('#loginMask')).not_to_be_visible();expect(page.locator('#btnLogout')).to_be_visible()
    expect(page.locator('#print-ip')).to_have_text('192.168.1.36')
    page.screenshot(path=str(args.output_dir/'desktop.png'),full_page=True)
    print('PASS desktop dashboard screenshot',flush=True)
    # Queue render and user cancel, preserve action target while polling.
    status['queue']['items']=[{'id':17,'kind':1,'peer':'192.168.1.100','ageMs':1000}]
    status['queue']['owner']=1
    expect(page.get_by_role('button',name='取消等待作业 #17')).to_be_visible(timeout=5000)
    page.get_by_role('button',name='取消等待作业 #17').click()
    expect(page.locator('#q-items')).to_have_text('没有等待中的打印任务',timeout=6000)
    assert seen[-1]==('/api/queue/cancel','id=17')
    print('PASS queue cancellation',flush=True)
    status['queue']['owner']=0
    page.locator('#tab-pr').click()
    expect(page.locator('#btn-testpage')).to_be_enabled(timeout=5000)
    page.locator('#btn-testpage').click()
    expect(page.locator('#toast')).to_contain_text('打印通道正忙')
    print('PASS error from testpage API',flush=True)
    # On a lost USB connection, manual reconnect stays available; pending
    # recovery prevents concurrent reset and does not falsely claim success.
    status['usb']['attached']=False
    status['printer'].update(state=0,ready=False,connected=False,recoveryRequired=True)
    expect(page.locator('#btn-resetprinter')).to_be_enabled(timeout=6000)
    page.locator('#btn-resetprinter').click()
    expect(page.locator('#btn-resetprinter')).to_be_disabled(timeout=6000)
    expect(page.locator('#hero-title')).to_have_text('正在自动重连 USB',timeout=6000)
    assert seen[-1][0]=='/api/printer/reset'
    status['printer'].update(state=2,ready=True,connected=True,recoveryRequired=False,recoveryActive=False,recoveryPhase='USB 链路已重新连接')
    status['usb']['attached']=True;status['queue']['owner']=0
    status['ops'].update(usbReset=2,usbResetMsg='USB 链路已重新连接')
    expect(page.locator('#btn-resetprinter')).to_be_enabled(timeout=6000)
    print('PASS USB reconnect with disconnected printer and exclusive maintenance',flush=True)

    page.locator('#tab-sys').click();expect(page.locator('#ota-install')).to_be_enabled(timeout=7000)
    page.screenshot(path=str(args.output_dir/'system.png'),full_page=True)
    page.locator('#ota-install').click();expect(page.locator('#ota-state')).to_have_text('安装中')
    assert seen[-1]==('/api/ota/install','version=2.10.1')
    expect(page.locator('#fw-btn')).to_be_disabled()
    expect(page.locator('#ota-progress')).to_be_visible(timeout=6000)
    ota.update(state='current',busy=False,progress=0,available=False)
    expect(page.locator('#ota-state')).to_have_text('已是最新',timeout=6000)
    print('PASS OTA install exact version and progression',flush=True)
    # Stale status disables commands and announces offline.
    fail_status=True;expect(page.locator('#linkStale')).to_be_visible(timeout=6000)
    expect(page.locator('#fw-btn')).to_be_disabled()
    fail_status=False
    expect(page.locator('#linkStale')).not_to_be_visible(timeout=6000)
    assert not errors,errors
    ctx.close()
    print('PASS stale connection, UI locks',flush=True)
    # Mobile rendering of authenticated page, default password restriction.
    auth['needChange']=True
    ota.update(state='unconfigured',configured=False,latestVersion='',available=False,busy=False)
    ctx=browser.new_context(viewport={'width':390,'height':844},device_scale_factor=1,is_mobile=True,has_touch=True)
    ctx.route('http://printserver.test/**',handler);m=ctx.new_page();m.on('pageerror',lambda e:errors.append(str(e)));m.goto('http://printserver.test/')
    expect(m.locator('#needChange')).to_be_visible();expect(m.locator('#hero-title')).to_have_text('请修改管理员密码')
    m.locator('#tab-sys').click();expect(m.locator('#ota-state')).to_have_text('未配置')
    expect(m.locator('#ota-check')).to_be_disabled();expect(m.locator('#fw-btn')).to_be_disabled()
    m.locator('#tab-net').click();expect(m.locator('#scan-btn')).to_be_enabled()
    m.locator('#tab-ov').click();m.screenshot(path=str(args.output_dir/'mobile-setup.png'),full_page=True)
    assert m.evaluate('document.documentElement.scrollWidth <= window.innerWidth'),m.evaluate('[document.documentElement.scrollWidth,window.innerWidth]')
    ctx.close()
    print('PASS mobile default password and unconfigured OTA',flush=True)
    # Mobile ready view, no horizontal overflow, system sections.
    auth['needChange']=False
    ctx=browser.new_context(viewport={'width':390,'height':844},device_scale_factor=1,is_mobile=True,has_touch=True)
    ctx.route('http://printserver.test/**',handler);m=ctx.new_page();m.goto('http://printserver.test/')
    expect(m.locator('#hero-title')).to_have_text('打印连接已就绪')
    m.screenshot(path=str(args.output_dir/'mobile.png'),full_page=True)
    m.locator('#tab-sys').click();expect(m.locator('#ota-state')).to_have_text('未配置');m.screenshot(path=str(args.output_dir/'mobile-system.png'),full_page=True)
    assert m.evaluate('document.documentElement.scrollWidth <= window.innerWidth')
    assert m.evaluate("document.querySelector('.tabs').scrollWidth <= document.querySelector('.tabs').clientWidth+1")
    assert m.locator('#pw-new').get_attribute('minlength')=='8'
    m.locator('#btnLogout').click();expect(m.locator('#loginMask')).to_be_visible()
    assert not errors,errors
    browser.close()
print('PASS: mocked desktop and mobile dashboard, queue cancellation, error reporting, OTA version confirmation, online/offline and password restrictions, no browser JS errors.')
