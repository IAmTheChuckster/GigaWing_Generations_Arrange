"""Find known DirectMusic / DirectShow COM GUIDs in game.exe.  Usage: python com_guids.py game.exe"""
import uuid,sys,re
d=open(sys.argv[1],'rb').read()
known={
'd2ac2881-b39b-11d1-8704-00600893b1bd':'CLSID_DirectMusicPerformance','d2ac2892-b39b-11d1-8704-00600893b1bd':'CLSID_DirectMusicLoader',
'd2ac2882-b39b-11d1-8704-00600893b1bd':'CLSID_DirectMusicSegment','636b9f10-0c7d-11d1-95b2-0020afdc7421':'CLSID_DirectMusic',
'e436ebb3-524f-11ce-9f53-0020af0ba770':'CLSID_FilterGraph','56a868b1-0ad4-11ce-b03a-0020af0ba770':'IID_IMediaControl',
'56a868b6-0ad4-11ce-b03a-0020af0ba770':'IID_IMediaEvent','56a868c0-0ad4-11ce-b03a-0020af0ba770':'IID_IMediaEventEx',
'56a86895-0ad4-11ce-b03a-0020af0ba770':'IID_IBaseFilter','56a8689f-0ad4-11ce-b03a-0020af0ba770':'IID_IFilterGraph',
'56a868a9-0ad4-11ce-b03a-0020af0ba770':'IID_IGraphBuilder','56a868b2-0ad4-11ce-b03a-0020af0ba770':'IID_IMediaPosition',
'36b73880-c2c8-11cf-8b46-00805f6cef60':'IID_IMediaSeeking','56a868b4-0ad4-11ce-b03a-0020af0ba770':'IID_IVideoWindow',
'56a868b5-0ad4-11ce-b03a-0020af0ba770':'IID_IBasicVideo','56a868b3-0ad4-11ce-b03a-0020af0ba770':'IID_IBasicAudio',
}
found={}
for k,v in known.items():
    b=uuid.UUID(k).bytes_le
    for m in re.finditer(re.escape(b),d): found.setdefault(v,[]).append(hex(m.start()))
for v,o in found.items(): print(v,o)
for s in (b'DirectMusic',b'IDirectMusic',b'Segment',b'.sgt',b'.wav',b'.mpg',b'.dls',b'CLSID',b'quartz',b'DirectShow',b'FilterGraph',b'RenderFile',b'.ogg',b'.adx'):
    print(s.decode(),len(re.findall(re.escape(s),d)))
