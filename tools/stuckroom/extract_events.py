# Turns BBCF-IM DEBUG logs (untrusted, read-only) into a compact event stream for the replay test.
import sys,re,calendar
from datetime import datetime
TASKS={"idle":0,"network top menu":1,"network init + login":2,"profile sync":3,"ranked menu":4,"ranked match":5,"player match menu":6,"in player room":7,"enter 2D lobby":8,"in 2D lobby":9,"forced exit":13,"exit":14}
ts_re=re.compile(r"^\[(\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d{3})\]")
def ms(s):
    d=datetime.strptime(s,"%Y-%m-%d %H:%M:%S.%f"); return calendar.timegm(d.timetuple())*1000+d.microsecond//1000
out=sys.stdout
for path in sys.argv[1:]:
    out.write("FILE %s\n"%path)
    with open(path,encoding='utf-8',errors='replace') as f:
        for n,l in enumerate(f,1):
            m=ts_re.match(l)
            if not m: continue
            t=ms(m.group(1))
            if "[LobbyTrace]" in l:
                body=l.split("[LobbyTrace] ",1)[1].rstrip("\n")
                mm=re.match(r"network task: (.+?) \((\d+)\) -> (.+?) \((\d+)\), state 0x([0-9A-F]+)",body)
                if mm: out.write("%d %d T %s %d\n"%(t,n,mm.group(4),int(mm.group(5),16))); continue
                mm=re.match(r"network task (.+?): state 0x([0-9A-F]+) -> 0x([0-9A-F]+)",body)
                if mm and mm.group(1) in TASKS: out.write("%d %d T %d %d\n"%(t,n,TASKS[mm.group(1)],int(mm.group(3),16))); continue
                mm=re.match(r"net server: login (\d+) host (\d+) search (\d+) join (\d+) .*inSession (\d+)",body)
                if mm: out.write("%d %d S %s %s %s\n"%(t,n,mm.group(2),mm.group(4),mm.group(5))); continue
                mm=re.match(r"room: type 0x([0-9A-F]+) status (\d+) count (\d+) cap (\d+) \|(.*)",body)
                if mm:
                    ents=re.findall(r"\[(\d)\] (\d+) flags 0x([0-9A-F]+) match (\d+)",mm.group(5))
                    out.write("%d %d R %d %s %s %s %d"%(t,n,int(mm.group(1),16),mm.group(2),mm.group(3),mm.group(4),len(ents)))
                    for e in ents: out.write(" %s %s %d %s"%(e[0],e[1],int(e[2],16),e[3]))
                    out.write("\n"); continue
                if body.startswith("room: none"): out.write("%d %d R -1 0 0 0 0\n"%(t,n)); continue
                mm=re.match(r"CreateLobby\(.*\) call",body)
                if mm: out.write("%d %d CC\n"%(t,n)); continue
                mm=re.match(r"CreateLobby\(.*\) -> created \(EResult (\d+)\) lobby=(\d+)",body)
                if mm: out.write("%d %d CR %s\n"%(t,n,mm.group(2))); continue
                mm=re.match(r"CreateLobby\(.*\) -> ",body)
                if mm: out.write("%d %d CR 0\n"%(t,n)); continue
                mm=re.match(r"JoinLobby\((\d+), owner (\d+)\) call",body)
                if mm: out.write("%d %d JC %s %s\n"%(t,n,mm.group(1),mm.group(2))); continue
                mm=re.match(r"JoinLobby\((\d+), owner (\d+)\) -> success",body)
                if mm: out.write("%d %d JR %s\n"%(t,n,mm.group(1))); continue
                mm=re.match(r"JoinLobby\((\d+), owner (\d+)\) -> ",body)
                if mm: out.write("%d %d JR 0\n"%(t,n)); continue
                mm=re.match(r"LeaveLobby\((\d+)\)",body)
                if mm: out.write("%d %d L %s\n"%(t,n,mm.group(1))); continue
                mm=re.match(r"msg <- from (\d+)( \(NOT in our lobby/room\))?: 0x34 JoinReject len \d+ reason (\d+)",body)
                if mm: out.write("%d %d M34 %s %d %s\n"%(t,n,mm.group(1),0 if mm.group(2) else 1,mm.group(3))); continue
                mm=re.match(r"DIALOG shown: 0x([0-9A-F]+)",body)
                if mm: out.write("%d %d D %d\n"%(t,n,int(mm.group(1),16))); continue
                if body.startswith("dialog closed"): out.write("%d %d D 0\n"%(t,n)); continue
                mm=re.match(r"RequestLobbyList\(ownerID != '(\d+)'",body)
                if mm: out.write("%d %d ME %s\n"%(t,n,mm.group(1))); continue
            elif "[RankedListFilter] join attempt:" in l:
                mm=re.search(r"lobby=(\d+) owner=(\d+)",l); out.write("%d %d JA %s %s\n"%(t,n,mm.group(1),mm.group(2)))
            elif "[RankedListFilter] room after join (" in l or "[RankedListFilter] !!!" in l or "is not ranked (type" in l:
                out.write("%d %d INFO %s\n"%(t,n,l.split("] ",3)[-1].strip()[:160]))
            elif "[LobbyFixes] closed our orphaned" in l or "[LobbyFixes] still hosting" in l:
                out.write("%d %d INFO %s\n"%(t,n,l.split("] ",3)[-1].strip()[:160]))
            else:
                mm=re.search(r"visibility check: gstate=(\d+)",l) or re.search(r"MusicManager: .*GameState=(\d+)",l)
                if mm: out.write("%d %d G %s\n"%(t,n,mm.group(1)))
