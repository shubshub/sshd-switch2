#!/usr/bin/env python3
"""Drives Mario Kart World over the sshd plugin: picture from `video`, buttons from `stick`, `hold` and `press`.

  kart.py learn COURSE [SECONDS]   record the minimap while Smart Steering drives (one lap is enough), then make the map
  kart.py map COURSE               make the map again from the recording
  kart.py drive COURSE [SECONDS]   race; start it during the countdown. Auto-Accelerate must be on
  kart.py test COURSE              drive simulated laps on the map, no console needed

Offline races only. SWITCH=address and PORT are read from the environment. Needs numpy and opencv-python.
Positions are in minimap pixels: a 480x270 picture, from (320,40)."""
import atexit,subprocess,threading,time,os,sys,collections,cv2,numpy as np
HERE=os.path.dirname(os.path.abspath(__file__)); H=os.environ.get('SWITCH',''); PORT=os.environ.get('PORT','2222')
OUT=os.environ.get('OUT','/tmp/kart')                       # pictures and log of the last run
SSH=['ssh','-o','LogLevel=ERROR','-o','BatchMode=yes','-o','StrictHostKeyChecking=no','-o','UserKnownHostsFile=/dev/null','-p',PORT]
stop=threading.Event(); latest=[None,0.0,0]; cond=threading.Condition()
wrap=lambda a:(a+np.pi)%(2*np.pi)-np.pi

# ---- console ----
def video():
    p=subprocess.Popen(SSH+['-n',H,'video','200'],stdout=subprocess.PIPE,stderr=subprocess.DEVNULL,bufsize=0); atexit.register(p.kill); buf=bytearray()
    while not stop.is_set():
        d=p.stdout.read(65536)
        if not d: break
        buf+=d
        while (j:=buf.find(b'\xff\xd8\xff',3))>=0:
            f=bytes(buf[:j]); del buf[:j]
            if buf.find(b'\xff\xd8\xff',3)>=0: continue      # already a newer one
            im=cv2.imdecode(np.frombuffer(f,np.uint8),cv2.IMREAD_REDUCED_COLOR_2)
            if im is not None and im.shape[0]>=340:
                with cond: latest[:]=cv2.resize(im,(960,540)),time.time(),latest[2]+1; cond.notify_all()
    p.kill(); stop.set()
def pictures(sec):
    threading.Thread(target=video,daemon=True).start(); t0=time.time(); seen=0
    while time.time()-t0<sec and not stop.is_set() and not os.path.exists(OUT+'/stop'):
        with cond:
            if latest[2]==seen: cond.wait(1)
            im,ts,n=latest
        if n!=seen and im is not None: seen=n; yield im,ts-t0,time.time()-t0
class Shell:
    def __init__(s): s.p=subprocess.Popen(SSH+['-tt',H],stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,bufsize=0); s.th=None; s.wait()
    def wait(s):
        b=b''
        while not b.endswith(b'$ '):
            c=s.p.stdout.read(1)
            if not c: return
            b+=c
    def busy(s): return s.th is not None and s.th.is_alive()
    def run(s,cmd): s.p.stdin.write(cmd.encode()+b'\r'); s.th=threading.Thread(target=s.wait,daemon=True); s.th.start()
    def release(s): s.p.stdin.write(b'\x03')
    def close(s): s.p.kill()

# ---- minimap ----
X0,Y0,MW,MH=640,80,320,420
GX,GY=np.meshgrid(np.arange(MW)/2,np.arange(MH)/2)
r=np.hypot(*np.mgrid[-16:17,-16:17]); RING=np.where(abs(r-10.6)<1.3,1.,np.where((abs(r-14)<1.3)|(abs(r-7.5)<1.3),-.5,0))      # the own marker has a white ring
RING[RING>0]/=RING[RING>0].sum(); RING[RING<0]/=-RING[RING<0].sum()
def marker(crop,where,lo=28):
    """own marker in the crop, only where `where` is true -> (point, score) or None"""
    g=crop.min(2).astype(np.float32); f=cv2.filter2D(g,-1,RING.astype(np.float32),borderType=cv2.BORDER_REPLICATE); h=np.where(where,f,-99)
    _,v,_,(x,y)=cv2.minMaxLoc(h)
    if v<lo: return None
    q=np.array([x,y],float)
    if 0<x<MW-1 and 0<y<MH-1:
        for k,(a,b) in enumerate(((f[y,x-1],f[y,x+1]),(f[y-1,x],f[y+1,x]))): q[k]+=np.clip((a-b)/min(2*(a+b-2*v),-1e-6),-.5,.5)
    return q/2,v
def smooth(a,n):
    k=np.hanning(n+2)[1:-1]; k/=k.sum(); a=np.asarray(a,float); p=np.concatenate([a[-n:],a,a[:n]]); f=lambda c:np.convolve(c,k,'same')[n:-n]
    return f(p) if a.ndim==1 else np.stack([f(c) for c in p.T],1)
def even(P,ds=.5):
    Q=np.vstack([P,P[:1]]); s=np.r_[0,np.cumsum(np.hypot(*np.diff(Q,axis=0).T))]; g=np.linspace(0,s[-1],int(s[-1]/ds),endpoint=False)
    return np.stack([np.interp(g,s,Q[:,k]) for k in(0,1)],1)
def normals(C): T=np.roll(C,-3,0)-np.roll(C,3,0); return np.c_[-T[:,1],T[:,0]]/np.hypot(*T.T)[:,None]
def make_map(name):
    z=np.load(f'{OUT}/{name}.npz'); t=z['t']; G=[cv2.imdecode(b,1) for b in np.split(z['g'],np.cumsum(z['n'])[:-1])]; tr=[]; last=None
    # 1. where the own marker went
    for g,tt in zip(G,t):
        w=np.ones((MH,MW),bool) if last is None or tt-last[0]>3 else np.hypot(GX-last[1][0],GY-last[1][1])<4+16*(tt-last[0])
        m=marker(g,w)
        if m: last=(tt,m[0]); tr.append((tt,*m[0]))
    tr=np.array(tr); print('marker seen in',len(tr),'of',len(G))
    st=np.hypot(*np.diff(tr[:,1:],axis=0).T); s=np.r_[0,np.cumsum(st)]; jump=np.r_[0,np.cumsum(st>4+16*np.diff(tr[:,0]))]; e=0
    h=lambda i:(lambda v:np.arctan2(v[1],v[0]))(tr[i+8,1:]-tr[i,1:])
    for a in range(0,len(tr)-20,5):         # the first clean lap: back at the same place, going the same way
        d=np.hypot(*(tr[:,1:]-tr[a,1:]).T); k=[i for i in np.flatnonzero((s-s[a]>60)&(d<4)&(jump==jump[a])) if i+8<len(tr) and abs(wrap(h(i)-h(a)))<.7]
        if k: e=k[0]; break
    if not e: sys.exit('no full lap in the recording: record longer')
    while e+1<len(tr) and d[e+1]<d[e]: e+=1
    tr=tr[a:e]; e=len(tr)-1; s=s[a:]-s[a]
    P=even(tr[:e,1:]); P=even(smooth(P,9)); print('lap %.1f s, %.0f px'%(tr[e,0]-tr[0,0],s[e]))
    # 2. the track drawing is what stays the same while the picture behind it changes
    q=np.stack([(lambda x:x-cv2.GaussianBlur(x,(0,0),20))(g.astype(np.float32).mean(2)) for g in G[::max(1,len(G)//250)]]); q=np.median(q,0)
    at=lambda p:cv2.remap(q,(p[...,0]*2).astype(np.float32),(p[...,1]*2).astype(np.float32),cv2.INTER_LINEAR)
    hi=np.median(at(P[None])); th=(hi+np.median(q))/2; off=np.arange(-9,9.01,.25)
    # 3. move the line to the middle of the road
    med=lambda a,n:np.median([np.roll(a,j) for j in range(-n,n+1)],0)      # where the drawing splits around an island the edges jump
    for rnd in range(4):
        n=normals(P); v=at(P[:,None]+off[None,:,None]*n[:,None])>th; N=len(P); sh=np.full(N,np.nan); W=np.full(N,np.nan)
        for i in range(N):
            c=np.flatnonzero(v[i]); 
            if not len(c): continue
            a=b=int(c[abs(off[c]).argmin()])
            if abs(off[a])>2.5: continue
            while a>0 and v[i,a-1]: a-=1
            while b<len(off)-1 and v[i,b+1]: b+=1
            if a and b<len(off)-1 and .8<off[b]-off[a]<11: sh[i],W[i]=(off[a]+off[b])/2,off[b]-off[a]
        ok=~np.isnan(sh); x=np.arange(N); per=dict(period=N); f=smooth(med(np.interp(x,x[ok],sh[ok],**per),7),(31,21,13,9)[rnd]); W=smooth(med(np.interp(x,x[ok],W[ok],**per),7),5)
        P=P+f[:,None]*n; Q=np.c_[P,W]; g=np.r_[0,np.cumsum(np.hypot(*np.diff(np.vstack([P,P[:1]]),axis=0).T))]; P2=even(P); W=np.interp(np.linspace(0,g[-1],len(P2),endpoint=False),g[:-1],W); P=even(smooth(P2,7)); W=np.interp(np.linspace(0,1,len(P)),np.linspace(0,1,len(W)),W)
    print('turns %.2f times round'%(Course.total(P)),end=', '); print('road found on %.0f%%, width %s px'%(100*ok.mean(),np.percentile(W,[5,50,95]).round(1)))
    np.savez(f'{HERE}/courses/{name}.npz',C=P,W=W)
    v=cv2.cvtColor(np.clip((q-np.median(q))/(hi-np.median(q))*180,0,255).astype(np.uint8),cv2.COLOR_GRAY2BGR); v=cv2.resize(v,None,fx=3,fy=3)
    c=Course(name); poly=lambda p,col,w:cv2.polylines(v,[(p*6).astype(int)],True,col,w); poly(tr[:e,1:],(0,0,255),1); poly(P,(0,220,0),2); poly(c.C,(255,160,0),2); cv2.circle(v,tuple((P[0]*6).astype(int)),8,(0,255,255),2); cv2.imwrite(f'{OUT}/{name}-map.png',v)
class Course:
    def __init__(s,name,margin=1.1):
        z=np.load(f'{HERE}/courses/{name}.npz'); D,W=z['C'],z['W']; N=len(D); n=normals(D); s.D,s.W,s.N=D,W,N
        # racing line: the smoothest curve that stays `margin` px off the road's edge
        lim=np.clip(W/2-margin,0,2.5); lim=np.min([np.roll(lim,k) for k in range(-4,5)],0); e=np.zeros(N)
        for _ in range(6000):
            q=D+e[:,None]*n; e=np.clip(e+.5*(((np.roll(q,-8,0)+np.roll(q,8,0))/2-q)*n).sum(1),-lim,lim); e=(np.roll(e,1)+2*e+np.roll(e,-1))/4
        s.C=smooth(D+e[:,None]*n,9); s.HEAD=np.arctan2(*(np.roll(s.C,-3,0)-np.roll(s.C,3,0)).T[::-1]); s.DS=float(np.hypot(*(np.roll(s.C,-1,0)-s.C).T).mean())
        s.bend=wrap(np.roll(s.HEAD,-1)-s.HEAD); s.bs=smooth(s.bend,7)/s.DS
    total=staticmethod(lambda P:float(wrap(np.diff(np.arctan2(*(np.roll(P,-3,0)-np.roll(P,3,0)).T[::-1]),append=0)[:-1]).sum()/2/np.pi))
    def turn(s,i,a,b): return float(s.bend[(i+np.arange(int(a/s.DS),max(int(b/s.DS),int(a/s.DS)+1)))%s.N].sum())      # radians between a and b px ahead, right is plus
    def lasts(s,i,d):          # px until the road stops bending towards d (-1 left, 1 right)
        q=s.bs[(i+np.arange(int(40/s.DS)))%s.N]*d<.03; return float(q.argmax() if q.any() else len(q))*s.DS
    def near(s,p,i,back=6,fwd=16):
        j=(i+np.arange(int(-back/s.DS),int(fwd/s.DS)))%s.N; return int(j[np.hypot(*(s.C[j]-p).T).argmin()])
    def mask(s,j,d=7): b=s.C[j]; return np.hypot(GX[...,None]-b[:,0],GY[...,None]-b[:,1]).min(2)<d
class Ekf:
    """x, y, heading, speed. The stick gives the turn rate, so the heading does not lag behind"""
    x=None
    def start(s,p,h,v): s.x=np.array([p[0],p[1],h,v],float); s.P=np.diag([.3,.3,.1,2.])
    def step(s,dt,rate):
        x=s.x; c,q=np.cos(x[2]),np.sin(x[2]); F=np.eye(4); F[0,2]=-x[3]*q*dt; F[0,3]=c*dt; F[1,2]=x[3]*c*dt; F[1,3]=q*dt
        x+=dt*np.array([x[3]*c,x[3]*q,rate,0]); s.P=F@s.P@F.T+np.diag([.05,.05,.35,3.])*dt
    def fix(s,p,sd=.25):
        y=p-s.x[:2]; S=s.P[:2,:2]+np.eye(2)*sd**2
        if y@np.linalg.solve(S,y)>60: s.start(p,s.x[2],max(s.x[3],3)); s.P[2,2]=.6; return      # put back on the track by Lakitu
        K=s.P[:,:2]@np.linalg.inv(S); s.x+=K@y; s.P=(np.eye(4)-K@np.eye(2,4))@s.P; s.x[3]=np.clip(s.x[3],.1,16)
KN=dict(g=.9,da=.7,db=.25,k1=2.4,k2=.32,lead=.2,drift=.55)      # turn rate, rad/s: g x stick, or da + db x stick while drifting (measured). drift: a bend this sharp gets a drift. OUT/knobs changes them while driving
def control(c,x,i,dd=0):
    v=max(x[3],3); h=c.HEAD[i]; o=float((x[:2]-c.C[i])@np.array([-np.sin(h),np.cos(h)])); e=float(wrap(x[2]-h)); a=v*KN['lead']
    w=c.turn(i,a,a+2)/2*v-KN['k1']*np.clip(e,-.9,.9)-KN['k2']*np.clip(o,-2.5,2.5)
    return ((w-dd*KN['da'])/KN['db'] if dd else w/KN['g']),o,e

def learn(name,sec):
    G=[]; T=[]
    for im,ts,_ in pictures(sec):
        if not T or ts-T[-1]>=.09: G.append(cv2.imencode('.jpg',im[Y0:Y0+MH,X0:X0+MW],[1,92])[1].ravel()); T.append(ts)
    np.savez(f'{OUT}/{name}.npz',g=np.concatenate(G),n=[len(g) for g in G],t=T); make_map(name)
def drive(name,sec):
    c=Course(name); a=[Shell(),Shell(),Shell()]; aux=a[2]; E=Ekf(); et=fixt=0; i=0; hist=[(0,0.,0)]; k=0; last=nextsave=item=cool=0; since=0; dd=0; lost=0; n=0; on=False; go='go' in sys.argv
    log=open(OUT+'/drive.log','w'); every=c.mask(np.arange(0,c.N,4)); os.makedirs(OUT+'/fr',exist_ok=True)
    for f in os.listdir(OUT+'/fr'): os.remove(OUT+'/fr/'+f)
    rate=lambda q:next((d*KN['da']+v*KN['db'] if d else v*KN['g'] for t,v,d in reversed(hist) if t<=q-.17),0.)      # a push shows up in the picture about .17 s later
    for im,ts,now in pictures(sec):
        if os.path.exists(OUT+'/knobs'): KN.update(eval(open(OUT+'/knobs').read()))
        # start boost: hold A when the 2 shows
        if not go:
            q=im[170:290:2,430:550:2].astype(int); o=int(((q[...,2]>225)&(q[...,1]>90)&(q[...,1]<215)&(q[...,0]<70)).sum()); was=on; on=o>(200 if on else 330); n+=on and not was
            if n==2: go=True; aux.run('hold A 3s'); log.write('%.2f START\n'%now)
        # where am I
        crop=im[Y0:Y0+MH,X0:X0+MW]; best=marker(crop,every,60); m=None      # curls in the track drawing score about 40, the marker 80
        if E.x is not None: m=marker(crop,c.mask((i+np.arange(int(-6/c.DS),int((8+14*min(ts-fixt,4))/c.DS),3))%c.N))
        lost=lost+1 if best and (not m or best[1]>m[1]+20) else 0
        if best and (E.x is None or not go or lost>5): m=best; E.x=None; lost=0
        if m:
            p=m[0]
            if E.x is None or not go: i=int(np.hypot(*(c.C-p).T).argmin()); E.start(p,c.HEAD[i],.1); et=ts
            else:
                while et<ts-1e-3: d=min(.03,ts-et); E.step(d,rate(et+d)); et+=d
                E.fix(p)
            fixt=ts
        X=None; u=o=e=0
        if E.x is not None and go and now-fixt<2.5:
            X=E.x.copy(); q=max(et,ts)
            while q<now+.12: X[2]+=rate(q)*.03; X[0]+=X[3]*np.cos(X[2])*.03; X[1]+=X[3]*np.sin(X[2])*.03; q+=.03
            i=c.near(X[:2],i,3,30); u,o,e=control(c,X,i,dd)
            b,left=c.turn(i,1,8),c.turn(i,0,4)
            # drift: hold R through a long bend, let go for the boost when it ends
            if dd and not aux.busy(): dd=0; cool=now+.3
            if dd and now-since>.5 and (c.lasts(i,dd)<X[3]*.3 or o*dd>1 or e*dd>.45): aux.release(); dd=0; cool=now+.4
            if not dd and not aux.busy() and now>cool:
                if abs(b)/7*X[3]>KN['drift'] and c.lasts(i,np.sign(b))>max(9,X[3]*1.8) and m and u*b>0 and abs(o)<1.5: dd=int(np.sign(b)); since=now; aux.run('hold R 3500ms'); log.write('%.2f DRIFT %d at %d\n'%(now,dd,i))
                elif now-item>1.5 and abs(c.turn(i,0,10))<.45: item=now; aux.run('press L')
        x=dd*100 if dd and now-since<.25 else int(np.clip(u*100,-100,100))
        if now>=nextsave:
            v=cv2.resize(im,(480,270)); cv2.circle(v,tuple((c.C[i]+(320,40)).astype(int)),2,(0,0,255),-1); cv2.arrowedLine(v,(240,190),(240+x,150),(0,0,255),3)
            cv2.putText(v,'%.1f %s'%(now,'DRIFT' if dd else ''),(5,262),0,.5,(255,255,255),1); cv2.imwrite(OUT+'/fr/%05d.jpg'%int(now*10),v); nextsave=now+.5
        # two connections take turns, so one push starts just before the other ends
        if now-last>=.14 and not a[k%2].busy():
            a[k%2].run('stick left %d,0 170ms'%x); k+=1; last=now; hist.append((now,np.clip(x,-100,100)/100,dd if now-since>.3 else 0)); del hist[:-60]
            log.write('%.2f i=%d off=%.2f hd=%.2f sp=%.1f x=%d D=%d m=%s\n'%(now,i,o,e,X[3] if X is not None else 0,x,dd,'%.2f,%.2f'%tuple(m[0]) if m else '-')); log.flush()
    stop.set(); [s.close() for s in a]; print('end, pictures',latest[2],'pushes',k)
def test(name):
    c=Course(name); rng=np.random.default_rng(1); print('lap %.0f px'%(c.N*c.DS)); bad=0
    for v,g in((5,.9),(5,.75),(6.5,.9)):
        E=Ekf(); i=I=0; p=c.C[0].copy(); h=c.HEAD[0]; E.start(p,h,5); q=collections.deque([0]*3); off=[]; out=sat=0; K=int(3*c.N*c.DS/v*20)
        for k in range(K):
            r=q.popleft(); h+=r*g*.05; p=p+v*.05*np.array([np.cos(h),np.sin(h)]); E.step(.05,r*KN['g'])
            if k%2==0 and (k//40)%9: E.fix(p+rng.normal(0,.05,2))
            I=c.near(E.x[:2],I)
            if k%3==0: u=np.clip(control(c,E.x,I)[0],-1,1)
            q.append(u); sat+=abs(u)>=1; i=c.near(p,i); off.append(np.hypot(*(c.C[i]-p))); j=(i+np.arange(-20,20))%c.N; d=np.hypot(*(c.D[j]-p).T); out+=d.min()>c.W[j[d.argmin()]]/2
        print('speed %.1f turn %.2f: off the line %.2f mean %.2f max px, full stick %.0f%%, off the road %.1f%%'%(v,g,np.mean(off),max(off),100*sat/K,100*out/K)); bad=max(bad,out/K if (v,g)==(5,.9) else 0)
    assert bad<.05,'does not stay on the road'
if __name__=='__main__':
    if len(sys.argv)<3 or not H and sys.argv[1] in('learn','drive'): sys.exit(__doc__)
    os.makedirs(OUT,exist_ok=True); os.path.exists(OUT+'/stop') and os.remove(OUT+'/stop'); cmd,name=sys.argv[1:3]; sec=float(next((z for z in sys.argv[3:] if z!='go'),300 if cmd=='drive' else 100))
    dict(learn=lambda:learn(name,sec),map=lambda:make_map(name),drive=lambda:drive(name,sec),test=lambda:test(name))[cmd]()
