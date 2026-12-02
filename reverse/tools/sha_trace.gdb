set pagination off
set disable-randomization on
start
break qq_magic_napi_register
commands
silent
python
import gdb
out=gdb.execute("info proc mappings",to_string=True)
base=None
for l in out.splitlines():
    if 'wrapper.node' in l and 'r--p' in l:
        base=int(l.split()[0],16); break
gdb.execute("break *%d"%(base+0x35916e0))
gdb.execute("commands\nsilent\nset $sgn=1\ncontinue\nend")
gdb.execute("break *%d"%(base+0x696421e))
gdb.execute("commands\nsilent\nif $sgn==1\nprintf \"SHA\\n\"\nend\ncontinue\nend")
end
continue
end
set $sgn=0
continue
