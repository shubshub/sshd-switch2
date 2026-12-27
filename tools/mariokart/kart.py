#!/usr/bin/env python3
"""Drives Mario Kart World over the sshd plugin: picture from `video`, buttons from `stick`, `hold` and `press`.

  kart.py learn COURSE [SECONDS]   record the minimap while Smart Steering drives (one lap is enough), then make the map
  kart.py map COURSE               make the map again from the recording
  kart.py drive COURSE [SECONDS]   race; start it during the countdown. Auto-Accelerate must be on
  kart.py test COURSE              drive simulated laps on the map, no console needed

courses/COURSE.txt holds points on the middle of the road, added by `drive` wherever Lakitu puts the kart back.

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
LEAN=.5      # how far to lean from the middle of the drawing (0) to the learning lap (1) at crossings
def make_map(name):
    z=np.load(f'{OUT}/{name}.npz'); t=z['t']; G=[cv2.imdecode(b,1) for b in np.split(z['g'],np.cumsum(z['n'])[:-1])];
    # 1. the track drawing is what stays the same while the picture behind it changes
    q=np.stack([(lambda x:x-cv2.GaussianBlur(x,(0,0),20))(g.astype(np.float32).mean(2)) for g in G[::max(1,len(G)//250)]]); q=np.median(q,0)
    at=lambda p:cv2.remap(q,(p[...,0]*2).astype(np.float32),(p[...,1]*2).astype(np.float32),cv2.INTER_LINEAR)
    # 2. where the own marker went: once anywhere, to learn how bright the drawing is, then only on the drawing
    on=np.ones((MH,MW),bool)
    for _ in range(2):
        tr=[]; last=None
        for g,tt in zip(G,t):
            w=on if last is None or tt-last[0]>3 else on&(np.hypot(GX-last[1][0],GY-last[1][1])<4+16*(tt-last[0]))
            m=marker(g,w,28 if last else 60)
            if m: last=(tt,m[0]); tr.append((tt,*m[0]))
        hi=np.median(at(np.array(tr)[None,:,1:])); th=(hi+np.median(q))/2
        lab,_,st,_=(lambda z:(z[1],z[0],z[2],z[3]))(cv2.connectedComponentsWithStats((q>th).astype(np.uint8))); big=np.isin(lab,[j for j in range(1,len(st)) if st[j,4]>150])
        on=cv2.dilate(big.astype(np.uint8),np.ones((13,13),np.uint8))>0
    tr=np.array(tr); print('marker seen in',len(tr),'of',len(G))
    grid=tr[0,1:]; k=int(np.argmax(np.hypot(*(tr[:,1:]-grid).T)>8)); way=tr[k,1:]-grid      # the grid, and which way the race starts
    st=np.hypot(*np.diff(tr[:,1:],axis=0).T); s=np.r_[0,np.cumsum(st)]; jump=np.r_[0,np.cumsum(st>4+16*np.diff(tr[:,0]))]; e=0
    best=None
    for a in range(0,len(tr)-20,8):         # of all clean laps (back at the same place, going the same way) the one with the least zigzag
        d=np.hypot(*(tr[:,1:]-tr[a,1:]).T); k=[i for i in np.flatnonzero((s-s[a]>60)&(d<4)&(jump==jump[a])) if i+60<len(tr) and np.hypot(*(tr[i+20:i+61:20,1:]-tr[a+20:a+61:20,1:]).T).max()<12]
        if not k: continue
        e=k[0]
        while e+1<len(tr) and d[e+1]<d[e]: e+=1
        C=smooth(even(tr[a:e,1:]),5); w=abs(wrap(np.diff(np.arctan2(*(np.roll(C,-3,0)-C).T[::-1])))).sum()
        if best is None or w<best[0]: best=w,a,e
    if not best: sys.exit('no full lap in the recording: record longer')
    _,a,e=best
    tr=tr[a:e]; e=len(tr)-1; s=s[a:]-s[a]
    TR=even(tr[:e,1:]); P=even(smooth(TR,9)); print('lap %.1f s, %.0f px'%(tr[e,0]-tr[0,0],s[e]))
    off=np.arange(-9,9.01,.25)
    # 3. move the line to the middle of the road
    med=lambda a,n:np.median([np.roll(a,j) for j in range(-n,n+1)],0)      # where the drawing splits around an island the edges jump
    for rnd in range(4):
        n=normals(P); v=at(P[:,None]+off[None,:,None]*n[:,None])>th; N=len(P); sh=np.full(N,np.nan); W=np.full(N,np.nan)
        ap=abs((np.arange(N)[:,None]-np.arange(N)+N//2)%N-N//2)>50; cross=((np.hypot(*(P[:,None]-P[None]).transpose(2,0,1))<4)&ap).any(1)
        for i in range(N):
            c=np.flatnonzero(v[i])
            if not len(c) or cross[i]: continue      # where the track crosses itself its edges mean nothing
            a=b=int(c[abs(off[c]).argmin()])
            if abs(off[a])>2.5: continue
            while a>0 and v[i,a-1]: a-=1
            while b<len(off)-1 and v[i,b+1]: b+=1
            if a and b<len(off)-1 and .8<off[b]-off[a]<11: sh[i],W[i]=(off[a]+off[b])/2,off[b]-off[a]
        ok=~np.isnan(sh); x=np.arange(N); per=dict(period=N)
        gap=cv2.dilate(np.tile((~ok).astype(np.uint8),3)[None],np.ones((1,9),np.uint8))[0][N:2*N]>0      # jumps and crossings: join the middles of the road on both sides with a curve
        raw=np.flatnonzero(~ok&~cross); jumps=[P[g[0]%N] for g in np.split(raw,np.flatnonzero(np.diff(raw)>6)+1) if len(g)>4] if len(raw) else []      # where the road ends in the air
        mid=P+np.nan_to_num(sh)[:,None]*n; W[gap]=2.4
        gi=np.flatnonzero(gap); Pg=P.copy(); hTR=np.roll(TR,-3,0)-np.roll(TR,3,0)
        for g in (np.split(gi,np.flatnonzero(np.diff(gi)>1)+1) if len(gi) else []):
            a0,b0=g[0]-1,g[-1]+1; L=b0-a0; p0,p1=(np.median([mid[(j+s)%N]-(P[(j+s)%N]-P[j%N]) for s in rs],0) for j,rs in((a0,range(-6,1)),(b0,range(0,7))))
            m0,m1=(mid[a0%N]-mid[(a0-10)%N])/10*L,(mid[(b0+10)%N]-mid[b0%N])/10*L; z=np.arange(1,L)[:,None]/L; g=g%N
            Pg[g]=(2*z**3-3*z**2+1)*p0+(z**3-2*z**2+z)*m0+(3*z**2-2*z**3)*p1+(z**3-z**2)*m1
            # at a crossing the drawing also holds the other road and its roofs: lean towards the learning lap there, unless that flew over it far from the road
            k=np.flatnonzero(cross[g])
            if not len(k): continue
            d=np.hypot(*(TR[None]-Pg[g][:,None]).transpose(2,0,1))+99*((np.roll(P,-3,0)-np.roll(P,3,0))[g]@hTR.T<0); b=d.argmin(1)
            if d.min(1)[k].max()<3.5: w=np.minimum(1,np.minimum(np.arange(L-1)-k[0]+8,k[-1]+8-np.arange(L-1)).clip(0)/16)*LEAN; Pg[g]+=w[:,None]*(TR[b]-Pg[g]); print('crossing at',g[k[0]],'to',g[k[-1]],'%.1f px'%d.min(1)[k].max())
        sh[gap]=((Pg-P)*n).sum(1)[gap]
        ok=~np.isnan(sh); f=smooth(med(np.interp(x,x[ok],sh[ok],**per),7),(31,21,13,9)[rnd]); W=smooth(med(np.where(ok,W,2.4),7),5)      # no road seen: a jump or a crossing, stay in the middle
        P=P+f[:,None]*n; Q=np.c_[P,W]; g=np.r_[0,np.cumsum(np.hypot(*np.diff(np.vstack([P,P[:1]]),axis=0).T))]; P2=even(P); W=np.interp(np.linspace(0,g[-1],len(P2),endpoint=False),g[:-1],W); P=even(smooth(P2,7)); W=np.interp(np.linspace(0,1,len(P)),np.linspace(0,1,len(W)),W)
    print('jumps',len(jumps),end=', '); print('turns %.2f times round'%(Course.total(P)),end=', '); print('road found on %.0f%%, width %s px'%(100*ok.mean(),np.percentile(W,[5,50,95]).round(1)))
    T=np.roll(P,-3,0)-np.roll(P,3,0); d=np.hypot(*(P-grid).T)+99*(T@way<.5*np.hypot(*T.T)*np.hypot(*way)); print('grid at',grid.round(1),'point',d.argmin(),'%.1f px off'%d.min())
    if d.min()>6: sys.exit('the recording must begin on the grid')
    np.savez(f'{HERE}/courses/{name}.npz',C=P,W=W,start=d.argmin(),jumps=[np.hypot(*(P-j).T).argmin() for j in np.reshape(jumps,(-1,2))])
    v=cv2.cvtColor(np.clip((q-np.median(q))/(hi-np.median(q))*180,0,255).astype(np.uint8),cv2.COLOR_GRAY2BGR); v=cv2.resize(v,None,fx=3,fy=3)
    c=Course(name); poly=lambda p,col,w:cv2.polylines(v,[(p*6).astype(int)],True,col,w); poly(tr[:e,1:],(0,0,255),1); poly(P,(0,220,0),2); poly(c.C,(255,160,0),2); cv2.circle(v,tuple((P[0]*6).astype(int)),8,(0,255,255),2); cv2.imwrite(f'{OUT}/{name}-map.png',v)
class Course:
    def __init__(s,name,margin=1.7):
        z=np.load(f'{HERE}/courses/{name}.npz'); D,W=z['C'],z['W']; N=len(D); n=normals(D); s.D,s.W,s.N,s.start,s.n,s.jumps=D,W,N,int(z['start']),n,[int(j) for j in z['jumps']]
        # where Lakitu puts the kart back is the middle of the road: move the map there (`drive` collects these points)
        s.lakitu=f'{HERE}/courses/{name}.txt'; q=np.loadtxt(s.lakitu,ndmin=2) if os.path.exists(s.lakitu) else np.empty((0,2)); a=b=0
        for u in q:
            d=np.hypot(*(D-u).T); i=d.argmin()
            if d[i]<4: g=np.exp(-(((np.arange(N)-i+N//2)%N-N//2)/7.)**2/2); a=a+g*((u-D[i])@n[i]); b=b+g
        if len(q): f=a/(b+.1); s.W=W=np.maximum(W-2*abs(f),np.minimum(W,2.4)); s.D=D=smooth(D+f[:,None]*n,5); s.n=n=normals(D)      # and what the drawing has too much on one side is kerb or wall, not road
        # racing line: the smoothest curve that stays `margin` px off the road's edge
        lim=np.clip(W/2-margin,0,2.5); lim=np.min([np.roll(lim,k) for k in range(-4,5)],0); e=np.zeros(N)
        for _ in range(6000):
            q=D+e[:,None]*n; e=np.clip(e+.5*(((np.roll(q,-8,0)+np.roll(q,8,0))/2-q)*n).sum(1),-lim,lim); e=(np.roll(e,1)+2*e+np.roll(e,-1))/4
        s.C=smooth(D+e[:,None]*n,9); s.HEAD=np.arctan2(*(np.roll(s.C,-3,0)-np.roll(s.C,3,0)).T[::-1]); s.DS=float(np.hypot(*(np.roll(s.C,-1,0)-s.C).T).mean())
        s.bend=wrap(np.roll(s.HEAD,-1)-s.HEAD); s.bs=smooth(s.bend,7)/s.DS
    total=staticmethod(lambda P:float(wrap(np.diff(np.arctan2(*(np.roll(P,-3,0)-np.roll(P,3,0)).T[::-1]),append=0)[:-1]).sum()/2/np.pi))
    def turn(s,i,a,b): return float(s.bend[(i+np.arange(int(a/s.DS),max(int(b/s.DS),int(a/s.DS)+1)))%s.N].sum())      # radians between a and b px ahead, right is plus
    def straight(s,i,far=16):      # an item may be a mushroom: only where the road runs on wide and straight, without a jump
        return s.W[(i+np.arange(int(far/s.DS)))%s.N].min()>2.3 and max(abs(s.turn(i,0,q)) for q in range(4,far+1,4))<.5 and min([((j-i+4)%s.N-4)*s.DS for j in s.jumps],default=99)>far
    def near(s,p,i,back=6,fwd=16):
        j=(i+np.arange(int(-back/s.DS),int(fwd/s.DS)))%s.N; return int(j[np.hypot(*(s.C[j]-p).T).argmin()])
    def mask(s,j,d=7): b=s.C[j]; return cv2.resize((np.hypot(GX[::6,::6,None]-b[:,0],GY[::6,::6,None]-b[:,1]).min(2)<d).astype(np.uint8),(MW,MH),interpolation=cv2.INTER_NEAREST)>0
    def find(s,p,i):          # nearest point; where the track crosses itself, the branch we would reach next
        d=np.hypot(*(s.C-p).T); j=np.flatnonzero(d<d.min()+2); return int(j[((j-i+int(15/s.DS))%s.N).argmin()])
class Ekf:
    """x, y, heading, speed. The stick gives the turn rate, so the heading does not lag behind"""
    x=None
    def start(s,p,h,v): s.x=np.array([p[0],p[1],h,v],float); s.P=np.diag([.3,.3,.1,2.])
    def step(s,dt,rate):
        x=s.x; c,q=np.cos(x[2]),np.sin(x[2]); F=np.eye(4); F[0,2]=-x[3]*q*dt; F[0,3]=c*dt; F[1,2]=x[3]*c*dt; F[1,3]=q*dt
        x+=dt*np.array([x[3]*c,x[3]*q,rate,0]); s.P=F@s.P@F.T+np.diag([.05,.05,.35,3.])*dt
    def fix(s,p,sd=.25):
        y=p-s.x[:2]; S=s.P[:2,:2]+np.eye(2)*sd**2
        if y@np.linalg.solve(S,y)>60: s.x=None; return      # put back on the track by Lakitu: start again
        K=s.P[:,:2]@np.linalg.inv(S); s.x+=K@y; s.P=(np.eye(4)-K@np.eye(2,4))@s.P; s.x[3]=np.clip(s.x[3],.1,16)
KN=dict(g=1.15,da=.9,db=.3,slip=.85,up=.3,down=.35,k1=2.4,k2=.32,lead=.2,drift=.5,stiff=.36,cruise=4.9,wide=.5,c0=.38,c1=.32)      # turn rate, rad/s: g x stick, or da + db x stick while drifting (measured).
# slip: a drifting kart points this much further into the bend than it moves; up, down: seconds to get there and back. On release it goes where it points. drift: least turn ahead, rad, to try one. wide: px further out while drifting, for it always ends further in. c0, c1: charge per second, more when steering into the bend (sparks after 1.7 to 2.6 s). OUT/knobs changes them while driving
def turns(v): return KN['g']*(1-KN['stiff']*min(1,max(0,(v/KN['cruise']-1)/.27)))      # full stick, rad/s: a boosted kart turns a third less, in every class (measured)
def slide(dd,slip): return (dd*KN['slip']-slip)/KN['up' if dd else 'down']
def control(c,x,i,dd=0,slip=0.):
    """stick (beyond -1..1 means more than it can do), px right of the line, heading error"""
    v=max(x[3],3); h=c.HEAD[i]; o=float((x[:2]-c.C[i])@np.array([-np.sin(h),np.cos(h)])); e=float(wrap(x[2]-h)); a=v*KN['lead']
    w=c.turn(i,a,a+2)/2*v-KN['k1']*np.clip(e+(0 if dd else slip),-.9,.9)-KN['k2']*np.clip(o+dd*KN['wide'],-2.5,2.5)
    for j in c.jumps:      # a kart in the air hardly turns: point it at the landing before it leaves the ramp
        d=((j-i+c.N//2)%c.N-c.N//2)*c.DS
        if not dd and -4<d<v*.7: t=c.C[(j+16)%c.N]-x[:2]; w=-KN['k1']*1.5*float(wrap(x[2]-np.arctan2(t[1],t[0])))
    return ((w+slide(dd,slip)-dd*KN['da'])/KN['db'] if dd else w/turns(v)),o,e
def roll(c,x,i,slip,dd,T,tail=1.3,dt=.07):
    """drift for T more seconds, let go, and drive on: how far off the road that gets, px (below 0: stays on it), and the charge won (1: blue sparks)"""
    x=x.copy(); t=0; worst=-9.; got=0
    while t<T+tail:
        d=dd if t<T else 0; v=x[3]*(1 if d or not T else 1.2); u=min(1,max(-1,control(c,x,i,d,slip)[0])); ds=slide(d,slip); got+=d*d*(KN['c0']+KN['c1']*max(0,u*d))*dt; w=(d*KN['da']+u*KN['db'] if d else u*turns(v))-ds
        slip+=ds*dt; x[2]+=w*dt; x[0]+=v*np.cos(x[2])*dt; x[1]+=v*np.sin(x[2])*dt; t+=dt
        i=c.near(x[:2],i,2,5); worst=max(worst,abs(float((x[:2]-c.D[i])@c.n[i]))-c.W[i]/2+.5)
    return worst,got
def plan(c,x,i,slip=0.):
    """(side, seconds) of the shortest drift from here that gives sparks, so a boost, and stays on the road, or None"""
    v=x[3]; b=c.turn(i,v*.3,v*1.8)
    if abs(b)<KN['drift'] or abs(slip)>.15 or not .7<v/KN['cruise']<1.75: return None      # still sliding from the last one. Slower: just hit something. Boosted: drifting is the way round, it turns as well as ever
    dd=int(np.sign(b))
    if control(c,x,i)[2]*dd>.12: return None      # already pointing into the bend: it would end up on the inside
    return next(((dd,T) for T in(1.7,2.,2.4,2.8,3.2) for w,got in[roll(c,x,i,slip,dd,T)] if got>1.06 and w<-.2),None)
def learn(name,sec):
    G=[]; T=[]
    for im,ts,_ in pictures(sec):
        if not T or ts-T[-1]>=.09: G.append(cv2.imencode('.jpg',im[Y0:Y0+MH,X0:X0+MW],[1,92])[1].ravel()); T.append(ts)
    np.savez(f'{OUT}/{name}.npz',g=np.concatenate(G),n=[len(g) for g in G],t=T); make_map(name)
def drive(name,sec):
    c=Course(name); a=hand,aux=Shell(),Shell(); E=Ekf(); et=fixt=0; i=c.start; hist=[(0,0.,0)]; k=0; last=nextsave=item=cool=0; since=0; dd=0; lost=0; n=0; on=False; bg=collections.deque(maxlen=200); rise=0; x=0; still=back=0; speeds=collections.deque(maxlen=900); down=None; blue=False; sparks=0; grid=None; trick=0; go='go' in sys.argv
    log=open(OUT+'/drive.log','w'); every=c.mask(np.arange(0,c.N,4)); os.makedirs(OUT+'/fr',exist_ok=True)
    for f in os.listdir(OUT+'/fr'): os.remove(OUT+'/fr/'+f)
    slip=0.
    def rate(q):            # how fast the direction of travel turns, and how fast the slide builds up; a push shows up in the picture about .17 s later
        v,d=next(((v,d) for t,v,d in reversed(hist) if t<=q-.17),(0.,0)); ds=(d*KN['slip']-slip)/KN['up' if d else 'down']
        return (d*KN['da']+v*KN['db'] if d else v*turns(E.x[3]))-ds,ds
    # One connection holds the stick: Ctrl-C ends the push that is running and the rest of the line starts the next, a few ms apart.
    # Two overlapping pushes would not do: the plugin centres the stick when the older one ends.
    cmd=[0,0]; n_push=[0]; t0=time.time(); threading.Thread(target=lambda:collections.deque(iter(lambda:os.read(hand.p.stdout.fileno(),4096),b''),0),daemon=True).start()
    def push():
        was=999; sent=wasd=0
        while not stop.is_set():
            x,d=cmd; q=time.time()
            if abs(x-was)>=4 or d!=wasd or q-sent>.4: hand.p.stdin.write(b'\x03stick left %d,0 700ms\r'%x); was=x; wasd=d; sent=q; n_push[0]+=1; hist.append((q-t0,x/100,d)); del hist[:-60]; time.sleep(.06)
            else: time.sleep(.005)
    threading.Thread(target=push,daemon=True).start()
    for im,ts,now in pictures(sec):
        if os.path.exists(OUT+'/knobs'): KN.update(eval(open(OUT+'/knobs').read()))
        # start boost: hold A when the 2 shows
        if not go:
            q=im[170:290:2,430:550:2].astype(int); o=int(((q[...,2]>225)&(q[...,1]>90)&(q[...,1]<215)&(q[...,0]<70)).sum()); was=on; bg.append((now,o)); base=min(o for t,o in bg if t>now-1.5); on=o>base+(120 if on else 250)      # the numbers come 1.1 s apart, over any background
            if on and not was: n=n+1 if now-rise<1.6 else 1; rise=now; log.write('%.2f COUNT %d\n'%(now,n))
            if n==2: go=True; aux.run('hold A 3s'); log.write('%.2f START\n'%now)
        # where am I
        crop=im[Y0:Y0+MH,X0:X0+MW]; best=marker(crop,every,60) if k%4==0 or E.x is None else None; m=None      # curls in the track drawing score about 40, the marker 80
        if E.x is not None: m=marker(crop,c.mask((i+np.arange(int(-6/c.DS),int((8+14*min(ts-fixt,4))/c.DS),3))%c.N))
        lost=lost+1 if best and (not m or best[1]>m[1]+20) else 0 if best else lost
        if best and (E.x is None or not go or lost>2): m=best; E.x=None; lost=0
        if m:
            p=m[0]
            if not go:
                if grid is None: grid=p
                if 2<np.hypot(*(p-grid))<9: go=True; log.write('%.2f moving: missed the countdown\n'%now)
            if go and .35<ts-fixt<1.5 and np.hypot(*(c.D-p).T).min()<2.5: down=[now,p]      # (longer or further off: pictures after the race) Lakitu puts the kart down, and there it stands for a moment
            if down and np.hypot(*(p-down[1]))>.6: down=None
            if down and now-down[0]>.3:
                if not os.path.exists(c.lakitu) or np.hypot(*(np.loadtxt(c.lakitu,ndmin=2)-p).T).min()>1: print('%.1f %.1f'%tuple(p),file=open(c.lakitu,'a')); log.write('%.2f LEARNED from Lakitu\n'%now)
                down=None
            if E.x is None or not go: i=c.find(p,i) if go else c.near(p,c.start,20,20); E.start(p,c.HEAD[i],.1); et=ts
            else:
                while et<ts-1e-3: d=min(.03,ts-et); w,ds=rate(et+d); E.step(d,w); slip+=ds*d; et+=d
                E.fix(p)
                if E.x is None or ts-fixt>1: i=c.find(p,i); E.start(p,c.HEAD[i],1.); slip=0.; et=ts; log.write('%.2f BACK at %d\n'%(now,i))      # Lakitu puts the kart down pointing along the road
            fixt=ts
        X=None; u=o=e=0
        if E.x is not None and go and now-fixt<2.5:
            X=E.x.copy(); q=max(et,ts)
            while q<now+.12: w,ds=rate(q); X[2]+=w*.03; X[0]+=X[3]*np.cos(X[2])*.03; X[1]+=X[3]*np.sin(X[2])*.03; q+=.03
            if abs(x)<50 and not dd and X[3]>3: speeds.append(X[3])      # how fast this class drives: 50cc 4.9 px/s
            if len(speeds)>80: KN['cruise']=float(np.median(speeds))
            i=c.near(X[:2],i,3,30); u,o,e=control(c,X,i,dd,slip)
            # drift: hold R through a bend, let go for the boost once there are sparks and the kart points down the road, or before if holding on runs off it
            if dd and not aux.busy(): dd=0; cool=now+.6
            if dd and X[3]<.5*KN['cruise']: aux.release(); dd=0; slip=0.; cool=now+1; log.write('%.2f HIT\n'%now)      # a shell or a banana: that drift is over
            q=im[360:524:2,350:610:2].astype(int); sparks=sparks+1 if dd and now-since>1 and ((q[...,0]>215)&(q[...,1]>130)&(q[...,2]<150)&(q[...,0]-q[...,2]>90)).sum()>100 else 0; blue|=sparks>1
            if dd and now-since>.4:
                r0,r1=roll(c,X,i,slip,dd,0)[0],roll(c,X,i,slip,dd,.25)[0]
                if r0<=r1 and (blue and now-since>1 or r1>0) or blue and r0<-1.2 or now-since>3.6:      # where it ends up is only known to 1 px: with sparks, let go at the best moment
                    aux.release(); dd=0; cool=now+.4; log.write('%.2f END after %.1f s, %s\n'%(now,now-since,'BOOST' if blue else 'no sparks'))
            # trick: tap R on leaving a ramp, for a boost on landing
            up=min([((j-i+4)%c.N-4)*c.DS for j in c.jumps],default=99)
            if up<X[3]*.15 and now-trick>2 and not dd and not aux.busy(): trick=now; aux.run('press R R'); log.write('%.2f TRICK at %d\n'%(now,i))
            if not dd and not aux.busy() and now>cool and m and up>X[3]*.6:
                if (pl:=plan(c,X,i,slip)) and up>X[3]*(pl[1]+1): dd=pl[0]; blue=False; sparks=0; since=now; aux.run('hold R 4s'); log.write('%.2f DRIFT %d at %d for %.1f s\n'%(now,dd,i,pl[1]))
                elif now-item>.9 and abs(e)<.2 and c.straight(i): item=now; aux.run('press L'); log.write('%.2f ITEM at %d\n'%(now,i))
        x=dd*100 if dd and now-since<.25 else int(np.clip(u*100,-100,100))
        # pushing against something: back out, with the stick the other way round
        if not go or X is None or X[3]>.6 or not m: still=max(still,now)
        if ts-fixt>.35: still=now+2      # after a rescue it stands for a while
        if now-still>1.5 and not aux.busy(): aux.run('hold B 1300ms'); back=now+1.3; still=now+1.5; log.write('%.2f STUCK at %d\n'%(now,i))
        if now<back: x=-x
        if now>=nextsave:
            v=cv2.resize(im,(480,270)); cv2.circle(v,tuple((c.C[i]+(320,40)).astype(int)),2,(0,0,255),-1); cv2.arrowedLine(v,(240,190),(240+x,150),(0,0,255),3)
            cv2.putText(v,'%.1f %s'%(now,'DRIFT' if dd else ''),(5,262),0,.5,(255,255,255),1); cv2.imwrite(OUT+'/fr/%05d.jpg'%int(now*10),v); nextsave=now+.5
        cmd[:]=x,dd; k+=1
        log.write('%.2f i=%d off=%.2f hd=%.2f sp=%.1f x=%d D=%d s=%.2f m=%s\n'%(now,i,o,e,X[3] if X is not None else 0,x,dd,slip,'%.2f,%.2f'%tuple(m[0]) if m else '-')); log.flush()
    stop.set(); [s.close() for s in a]; print('end, pictures %d, used %d, pushes %d'%(latest[2],k,n_push[0]))
def test(name):
    c=Course(name); rng=np.random.default_rng(1); print('lap %.0f px'%(c.N*c.DS)); bad=0
    for boost,g in((0,1.1),(0,.9),(1,1.1),(1,.95)):      # boost: two seconds in every seven at 1.5 times the speed, where the kart turns less
        V=KN['cruise']; E=Ekf(); i=I=0; v=V; p=c.C[0].copy(); h=c.HEAD[0]; E.start(p,h,V); q=collections.deque([0]*3); off=[]; out=sat=0; K=int(6*c.N*c.DS/V*20)
        for k in range(K):
            v+=(V*(1.5 if boost and k%140<40 else 1)-v)*.15; r=q.popleft(); h+=r*g/KN['g']*turns(v)*.05; p=p+v*.05*np.array([np.cos(h),np.sin(h)]); E.step(.05,r*turns(E.x[3])*.95)
            if k%2==0 and (k//40)%9: E.fix(p+rng.normal(0,.05,2))
            if E.x is None: E.start(p,h,v)
            I=c.near(E.x[:2],I)
            if k%3==0: u=np.clip(control(c,E.x,I)[0],-1,1)
            q.append(u); sat+=abs(u)>=1; i=c.near(p,i); off.append(np.hypot(*(c.C[i]-p))); j=(i+np.arange(-20,20))%c.N; d=np.hypot(*(c.D[j]-p).T); out+=d.min()>c.W[j[d.argmin()]]/2
        print('%s turn %.2f: off the line %.2f mean %.2f max px, full stick %.0f%%, off the road %.1f%%'%('boosts  ' if boost else 'no boost',g,np.mean(off),max(off),100*sat/K,100*out/K)); bad=max(bad,out/K if (boost,g)==(0,1.1) else 0)
    assert bad<.05,'does not stay on the road'
if os.path.exists(OUT+'/knobs'): KN.update(eval(open(OUT+'/knobs').read()))
if __name__=='__main__':
    if len(sys.argv)<3 or not H and sys.argv[1] in('learn','drive'): sys.exit(__doc__)
    os.makedirs(OUT,exist_ok=True); os.path.exists(OUT+'/stop') and os.remove(OUT+'/stop'); cmd,name=sys.argv[1:3]; sec=float(next((z for z in sys.argv[3:] if z!='go'),300 if cmd=='drive' else 100))
    dict(learn=lambda:learn(name,sec),map=lambda:make_map(name),drive=lambda:drive(name,sec),test=lambda:test(name))[cmd]()
