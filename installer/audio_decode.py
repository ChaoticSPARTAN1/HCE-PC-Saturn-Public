"""Bounded host decoding with pinned external tools and original audio shape."""
from dataclasses import dataclass
import hashlib
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import tempfile
import time

from .cache_reader import Budget, SourceError, checked_path
from .ogg_frames import vorbis_frames


@dataclass(frozen=True)
class DecodeLimits:
    encoded_bytes: int = 8 << 20
    pcm_bytes: int = 32 << 20
    log_bytes: int = 1 << 20
    seconds: float = 30.0

    def __post_init__(self):
        if any(not isinstance(v,int) or isinstance(v,bool) or v<=0 for v in (self.encoded_bytes,self.pcm_bytes,self.log_bytes)) or not isinstance(self.seconds,(int,float)) or isinstance(self.seconds,bool) or not 0<self.seconds<=3600:
            raise SourceError("INVALID_ARGUMENT", "Invalid audio decoding limits")


def xbox_wave(samples, rate, channels):
    """Wrap original complete Xbox ADPCM blocks without changing their bytes."""
    if not isinstance(samples,bytes) or not samples or not isinstance(channels,int) or isinstance(channels,bool) or channels not in (1,2) or not isinstance(rate,int) or isinstance(rate,bool) or rate not in (22050,44100) or len(samples)%(36*channels):
        raise SourceError("INTEGRITY", "Incomplete or unsupported Xbox ADPCM stream")
    frames=len(samples)//(36*channels)*64
    fmt=struct.pack("<HHIIHHHH",0x69,channels,rate,rate*36*channels//64,36*channels,4,2,64)
    body=b"WAVEfmt "+struct.pack("<I",len(fmt))+fmt+b"fact"+struct.pack("<II",4,frames)+b"data"+struct.pack("<I",len(samples))+samples
    return b"RIFF"+struct.pack("<I",len(body))+body,frames


class AudioDecoder:
    """Acceptance requires a successful context exit and stable tool hashes."""
    def __init__(self, tools, *, work_root=None):
        if not isinstance(tools,dict) or set(tools)!={"ffmpeg","ffprobe"}:
            raise SourceError("INVALID_ARGUMENT", "Both pinned audio tools are required")
        self.tools={}
        for name,row in tools.items():
            if not isinstance(row,dict) or not isinstance(row.get("sha256"),str) or not re.fullmatch("[0-9a-f]{64}",row["sha256"]):
                raise SourceError("INVALID_ARGUMENT", "Invalid audio tool pin")
            path=checked_path(row["path"])
            self.tools[name]={"path":path,"sha256":row["sha256"]}
        root=Path(__file__).resolve().parents[1]
        self.work=Path(work_root) if work_root is not None else root/".private/build/audio-decode"
        self.work=self.work.absolute()
        if self.work!=self.work.resolve() or not any(self.work.is_relative_to(root/name) for name in (".private","build")):
            raise SourceError("UNSAFE_PATH", "Audio work directory must stay in private project output")
        self.work.mkdir(parents=True,exist_ok=True)
        self.active=False
        self.verified_complete=False

    def _verify(self, *, hashes=False):
        for row in self.tools.values():
            value=row["path"].stat()
            identity=(value.st_dev,value.st_ino,value.st_size,value.st_mtime_ns,value.st_ctime_ns)
            if "identity" in row and identity!=row["identity"]:
                raise SourceError("INPUT_CHANGED", "Audio decoding tool changed during batch")
            if hashes and hashlib.sha256(row["path"].read_bytes()).hexdigest()!=row["sha256"]:
                raise SourceError("INTEGRITY", "Audio decoding tool differs from pinned bytes")
            row["identity"]=identity

    def __enter__(self):
        if self.active:
            raise SourceError("NOT_READY", "Audio decoder batch is already active")
        self.verified_complete=False
        self._verify(hashes=True)
        self.active=True
        return self

    def __exit__(self, kind, value, traceback):
        try:
            if kind is None:
                self._verify(hashes=True)
                self.verified_complete=True
        finally:
            self.active=False

    def _run(self, name, args, directory, budget, limits, output=None):
        self._verify()
        log=directory/(name+".log")
        stdout=directory/(name+".stdout")
        process=None
        try:
            with stdout.open("xb") as out,log.open("xb") as err:
                try:
                    process=subprocess.Popen([str(self.tools[name]["path"]),*args],stdin=subprocess.DEVNULL,stdout=out,stderr=err,
                                             creationflags=subprocess.CREATE_NO_WINDOW if os.name=="nt" else 0)
                except OSError as error:
                    raise SourceError("MISSING_DEPENDENCY", "Pinned audio decoding tool could not start") from error
                while process.poll() is None:
                    budget.check()
                    if log.stat().st_size>limits.log_bytes or stdout.stat().st_size>65536 or output is not None and output.exists() and output.stat().st_size>limits.pcm_bytes:
                        raise SourceError("CAPACITY", "Audio decoder output exceeds limit")
                    time.sleep(.02)
                budget.check()
                if process.returncode!=0:
                    raise SourceError("INTEGRITY", "Original audio could not be decoded")
            if log.stat().st_size>limits.log_bytes or stdout.stat().st_size>65536:
                raise SourceError("CAPACITY", "Audio decoder report exceeds limit")
            self._verify()
            return stdout.read_bytes()
        finally:
            if process is not None:
                if process.poll() is None:
                    process.terminate()
                    try:
                        process.wait(timeout=2)
                    except subprocess.TimeoutExpired:
                        process.kill()
                        process.wait(timeout=2)
                else:
                    process.wait()

    def decode(self, samples, *, format, rate, channels, expected_pcm_bytes=None, limits=DecodeLimits(), cancel=None):
        if not self.active:
            raise SourceError("NOT_READY", "Open a verified decoder batch first")
        if not isinstance(samples,bytes) or not 0<len(samples)<=limits.encoded_bytes or not isinstance(rate,int) or isinstance(rate,bool) or rate not in (22050,44100) or not isinstance(channels,int) or isinstance(channels,bool) or channels not in (1,2) or not isinstance(format,int) or isinstance(format,bool):
            raise SourceError("INVALID_ARGUMENT", "Invalid original audio payload or shape")
        if expected_pcm_bytes is not None and (not isinstance(expected_pcm_bytes,int) or isinstance(expected_pcm_bytes,bool) or not 0<expected_pcm_bytes<=limits.pcm_bytes or expected_pcm_bytes%(channels*2)):
            raise SourceError("CAPACITY", "Expected PCM size exceeds output limits")
        budget=Budget(limits.seconds,cancel)
        budget.check()
        if self.work!=self.work.resolve(strict=True):
            raise SourceError("UNSAFE_PATH", "Audio work directory changed before decoding")
        self._verify()
        eos_frames=None
        if format==0:
            if len(samples)%(2*channels) or len(samples)>limits.pcm_bytes or expected_pcm_bytes is not None and len(samples)!=expected_pcm_bytes:
                raise SourceError("INTEGRITY", "Original PCM extent differs from expected frames")
            pcm=samples
        elif format in (1,3):
            if format==1:
                data,frames=xbox_wave(samples,rate,channels)
                required=frames*channels*2
                if required>limits.pcm_bytes or expected_pcm_bytes is not None and required!=expected_pcm_bytes:
                    raise SourceError("CAPACITY", "Xbox ADPCM frame count differs from output admission")
                expected_pcm_bytes=required
            else:
                if expected_pcm_bytes is None or not samples.startswith(b"OggS"):
                    raise SourceError("INTEGRITY", "Vorbis decoding requires original compiled PCM size and Ogg stream")
                eos_frames=vorbis_frames(samples,rate=rate,channels=channels,cancel=budget.check)
                if eos_frames*channels*2!=expected_pcm_bytes:
                    raise SourceError("INTEGRITY", "Vorbis final granule differs from original compiled PCM size")
                data=samples
            temporary=tempfile.TemporaryDirectory(prefix="decode-",dir=self.work)
            try:
                directory=Path(temporary.name).resolve(strict=True)
                directory.relative_to(self.work)
                source=directory/("source.wav" if format==1 else "source.ogg")
                source.write_bytes(data)
                report=self._run("ffprobe",["-v","error","-protocol_whitelist","file,pipe","-show_entries","stream=codec_name,sample_rate,channels,duration_ts,time_base,start_time","-of","json",str(source)],directory,budget,limits)
                try:
                    streams=json.loads(report)["streams"]
                    shape=(streams[0]["codec_name"],int(streams[0]["sample_rate"]),streams[0]["channels"])
                except (ValueError,KeyError,IndexError,TypeError) as error:
                    raise SourceError("INTEGRITY", "Invalid audio decoder stream report") from error
                if len(streams)!=1 or shape!=(("adpcm_ima_xbox" if format==1 else "vorbis"),rate,channels):
                    raise SourceError("INTEGRITY", "Original audio codec, channels or sample rate differ")
                if format==3 and (streams[0].get("duration_ts")!=eos_frames or streams[0].get("time_base")!="1/"+str(rate) or streams[0].get("start_time")!="0.000000"):
                    raise SourceError("INTEGRITY", "Vorbis decoder positions differ from original granules")
                output=directory/"decoded.pcm"
                # The final original granule excludes codec overlap padding.
                tail=[] if eos_frames is None else ["-af","atrim=end_sample="+str(eos_frames)]
                self._run("ffmpeg",["-v","error","-nostdin","-xerror","-protocol_whitelist","file,pipe","-threads","1","-i",str(source),"-map","0:a:0","-map_metadata","-1","-fflags","+bitexact","-flags:a","+bitexact","-threads","1",*tail,"-c:a","pcm_s16le","-f","s16le","-fs",str(limits.pcm_bytes+1),str(output)],directory,budget,limits,output)
                if not output.is_file() or output.stat().st_size!=expected_pcm_bytes:
                    raise SourceError("INTEGRITY", "Decoded audio frame count differs from original source")
                pcm=output.read_bytes()
                budget.check()
            finally:
                Path(temporary.name).resolve(strict=True).relative_to(self.work)
                temporary.cleanup()
        else:
            raise SourceError("UNSUPPORTED_FORMAT", "Original audio codec is not qualified")
        return {"pcm_s16le":pcm,"frames":len(pcm)//(2*channels),"channels":channels,"sample_rate_hz":rate,
                "source_sha256":hashlib.sha256(samples).hexdigest(),"pcm_sha256":hashlib.sha256(pcm).hexdigest(),
                "tools":{name:row["sha256"] for name,row in self.tools.items()},"vorbis_eos_frames":eos_frames,"target_ready":False}
