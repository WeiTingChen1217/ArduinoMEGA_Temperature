# Install: py -m pip install pyserial
# Run: py upload_bmp.py COM10 (replace COM10 with your Mega port)
import pathlib,sys,time,serial
if len(sys.argv)!=2: raise SystemExit('Usage: py upload_bmp.py COM10')
data=pathlib.Path(__file__).with_name('BG.BMP').read_bytes()
if len(data)<54 or data[:2]!=b'BM': raise SystemExit('Invalid Windows BMP')
if len(data)!=int.from_bytes(data[2:6],'little'): raise SystemExit('BMP file-size header mismatch')
if int.from_bytes(data[18:22],'little',signed=True)!=480 or abs(int.from_bytes(data[22:26],'little',signed=True))!=320: raise SystemExit('BMP must be 480x320')
if int.from_bytes(data[28:30],'little')!=24 or int.from_bytes(data[30:34],'little')!=0: raise SystemExit('BMP must be uncompressed 24-bit')
BLOCK=512
with serial.Serial(sys.argv[1],115200,timeout=15,write_timeout=15) as ser:
    deadline=time.time()+25; ready=False
    while time.time()<deadline:
        line=ser.readline().decode('ascii','replace').strip()
        if line: print('<',line)
        if line=='READY': ready=True; break
        if line.startswith('ERROR:'): raise SystemExit(line)
    if not ready: raise SystemExit('No READY. Check COM port, uploader sketch, SD card.')
    ser.write(f'SIZE {len(data)}\n'.encode()); ser.flush()
    answer=ser.readline().decode('ascii','replace').strip(); print('<',answer)
    if answer!='GO': raise SystemExit('Arduino did not reply GO: '+answer)
    sent=0
    while sent<len(data):
        block=data[sent:sent+BLOCK]; ser.write(block); ser.flush()
        ack=ser.read(1)
        if ack!=b'K':
            extra=ser.readline().decode('ascii','replace').strip()
            raise SystemExit(f'Upload stopped at {sent}/{len(data)}. ACK={ack!r} {extra!r}')
        sent+=len(block)
        print(f'\rSent {sent}/{len(data)} bytes ({sent*100/len(data):.1f}%)',end='',flush=True)
    print(); result=ser.readline().decode('ascii','replace').strip(); print('<',result)
    if not result.startswith('DONE '): raise SystemExit('SD verification failed: '+result)
print('Success: BG.BMP saved and verified on SD card.')
