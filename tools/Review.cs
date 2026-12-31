// Encode the four 4K R10G10B10A2 readbacks from comparison.inl. No desktop capture.
// csc /nologo /optimize+ /r:System.Drawing.dll Review.cs
using System;
using System.IO;
using System.Drawing;
using System.Drawing.Imaging;
using System.Runtime.InteropServices;
using System.Threading.Tasks;
using System.IO.Compression;

class Review {
    const int W=3840,H=2160,N=W*H;
    static readonly double[] pq=new double[1024];
    static readonly byte[] srgb=new byte[65536];
    static readonly string[] names={"O","A","B","C"};
    static readonly byte[][] frames=new byte[4][];
    static readonly uint[] src=new uint[N*4];
    static readonly uint[] crcTable=new uint[256];
    static int Peak(uint x) {return (int)Math.Max(x&1023,Math.Max((x>>10)&1023,(x>>20)&1023));}
    static byte Enc(double n) {return srgb[(int)Math.Min(65535,Math.Max(0,n*65535+.5))];}
    static byte[] Render(int layer) {
        byte[] f=new byte[N*3];
        Parallel.For(0,H,y=>{
            for(int j=y*W;j<(y+1)*W;j++){
                uint c=src[layer*N+j];
                double u=pq[c&1023],v=pq[(c>>10)&1023],w=pq[(c>>20)&1023];
                double r=(1.660491*u-.587641*v-.072850*w)/203;
                double g=(-.124550*u+1.132900*v-.008350*w)/203;
                double b=(-.018151*u-.100579*v+1.118730*w)/203;
                double peak=Math.Max(r,Math.Max(g,b));
                double scale=peak<=.60 ? 1 : (1-.4*Math.Exp(-2.5*(peak-.60)))/peak;
                f[j*3]=Enc(b*scale);f[j*3+1]=Enc(g*scale);f[j*3+2]=Enc(r*scale);
            }
        });
        return f;
    }
    static void Save(string file, int width,int height, byte[] f) {
        using(var b=new Bitmap(width,height,PixelFormat.Format24bppRgb)){
            var box=b.LockBits(new Rectangle(0,0,width,height),ImageLockMode.WriteOnly,b.PixelFormat);
            for(int y=0;y<height;y++)Marshal.Copy(f,y*width*3,IntPtr.Add(box.Scan0,y*box.Stride),width*3);
            b.UnlockBits(box);
            b.Save(file,ImageFormat.Png);
        }
    }
    static byte[] Big(uint v) { return new byte[]{(byte)(v>>24),(byte)(v>>16),(byte)(v>>8),(byte)v}; }
    static void Chunk(Stream s,string type,byte[] data) {
        byte[] t=System.Text.Encoding.ASCII.GetBytes(type);
        s.Write(Big((uint)data.Length),0,4);
        uint crc=0xffffffff;
        foreach(var a in new byte[][]{t,data}) {
            s.Write(a,0,a.Length);
            for(int i=0;i<a.Length;i++) crc=crcTable[(crc^a[i])&255]^(crc>>8);
        }
        s.Write(Big(~crc),0,4);
    }
    // 10-bit full-range RGB expanded into a 16-bit PNG, recoverable by rounding to 10 bits.
    static void Native(string path,int layer) {
        using(var outPng=File.Create(path)){
            outPng.Write(new byte[]{137,80,78,71,13,10,26,10},0,8);
            var head=new byte[]{0,0,0,0,0,0,0,0,16,2,0,0,0};
            Big(W).CopyTo(head,0);Big(H).CopyTo(head,4);Chunk(outPng,"IHDR",head);
            Chunk(outPng,"cICP",new byte[]{9,16,0,1});
            Chunk(outPng,"sBIT",new byte[]{10,10,10});
            using(var mem=new MemoryStream()){
                uint a=1,b=0;
                mem.WriteByte(0x78);mem.WriteByte(0x01);
                using(var z=new DeflateStream(mem,CompressionLevel.Fastest,true)){
                    var row=new byte[W*6+1];
                    for(int y=0;y<H;y++){
                        int k=1;
                        for(int x=0;x<W;x++){
                            uint p=src[layer*N+y*W+x];
                            for(int channel=0;channel<3;channel++,p>>=10){
                                uint v=(p&1023);v=(v<<6)|(v>>4);
                                row[k++]=(byte)(v>>8);row[k++]=(byte)v;
                            }
                        }
                        for(int i=0;i<row.Length;i++){
                            a+=row[i];if(a>=65521)a-=65521;
                            b+=a;if(b>=65521)b-=65521;
                        }
                        z.Write(row,0,row.Length);
                    }
                }
                mem.Write(Big((b<<16)|a),0,4);
                Chunk(outPng,"IDAT",mem.ToArray());
            }
            Chunk(outPng,"IEND",new byte[0]);
        }
    }
    static double Y(byte[] f,int i){return (f[i*3]*.0722+f[i*3+1]*.7152+f[i*3+2]*.2126);}
    static double Residual(byte[] f, int j){
        return (12*Y(f,j)-2*(Y(f,j-1)+Y(f,j+1)+Y(f,j-W)+Y(f,j+W))-
            Y(f,j-W-1)-Y(f,j-W+1)-Y(f,j+W-1)-Y(f,j+W+1))/16;
    }
    static void Crop(string file,int x,int y,int w,int h) {
        if(x<0||y<0||x+w>W||y+h>H)throw new Exception("Bounds");
        var pixels=new byte[(w*2+4)*h*3];
        for(int k=1;k<=2;k++)for(int dy=0;dy<h;dy++){
            Buffer.BlockCopy(frames[k],((y+dy)*W+x)*3,pixels,((w*2+4)*dy+(k-1)*(w+4))*3,w*3);
        }
        Save(file,w*2+4,h,pixels);
        double ma=0,mb=0,sa=0,sb=0,sab=0,delta=0,changed=0,n=0;
        for(int dy=1;dy<h-1;dy++)for(int dx=1;dx<w-1;dx++){
            int j=(y+dy)*W+x+dx;
            double a=Y(frames[1],j), b=Y(frames[2],j);
            double ra=Residual(frames[1],j),rb=Residual(frames[2],j);
            ma+=a;mb+=b;sa+=ra*ra;sb+=rb*rb;sab+=ra*rb;
            delta+=Math.Abs(b-a);if(Math.Abs(b-a)>=5)changed++;n++;
        }
        Console.WriteLine("x={0}, y={1}, {2}x{3} meanY A/B={4:F2}/{5:F2} MAD={6:F2} >=5={7:P1} high RMS A/B={8:F2}/{9:F2} delta={10:P1} corr={11:F3}",
            x,y,w,h,ma/n,mb/n,delta/n,changed/n,Math.Sqrt(sa/n),Math.Sqrt(sb/n),Math.Sqrt(sb/sa)-1,sab/Math.Sqrt(sa*sb));
    }
    static void Metrics(int k){
        long changed=0,bright=0,dBright=0,sdr=0,total=0,d2=0,d5=0;
        int max=0;
        for(int j=0;j<N;j++){
            uint a=src[N+j]&0x3fffffff,b=src[k*N+j]&0x3fffffff;
            if(a!=b)changed++;
            if(Peak(a)>=669){bright++;if(a!=b)dBright++;}
            int m=0;
            for(int c=j*3;c<j*3+3;c++)m=Math.Max(m,Math.Abs(frames[k][c]-frames[1][c]));
            total+=m;max=Math.Max(m,max);
            if(m>0)sdr++;if(m>=2)d2++;if(m>=5)d5++;
        }
        Console.WriteLine("{0} vs A: RGB10 changed {1:N0}/{2} high>=669 changed {3}/{4} SDR8 pixels >=1/2/5 = {5:N0}/{6:N0}/{7:N0} mean maxChannel={8:F3} peak={9}",names[k],changed,N,dBright,bright,sdr,d2,d5,(double)total/N,max);
    }
    public static void Main(string[] args){
        for(int i=0;i<1024;i++) {
            double p=Math.Pow(i/1023.0,32.0/2523);
            pq[i]=10000*Math.Pow(Math.Max(p-.8359375,0)/(18.8515625-18.6875*p),16384.0/2610);
        }
        for(int i=0;i<65536;i++) {
            double l=i/65535.0;
            srgb[i]=(byte)Math.Round(255*(l<=.0031308?12.92*l:1.055*Math.Pow(l,1/2.4)-.055));
        }
        for(uint i=0;i<256;i++){
            uint crc=i;for(int j=0;j<8;j++)crc=(crc&1)!=0 ? 0xedb88320^(crc>>1) : crc>>1;
            crcTable[i]=crc;
        }
        if(new FileInfo(args[0]).Length!=N*16) throw new Exception("Expected four 4K planes");
        Buffer.BlockCopy(File.ReadAllBytes(args[0]),0,src,0,N*16);
        Directory.CreateDirectory(args[1]);
        string dir=args[1]+Path.DirectorySeparatorChar;
        for(int k=1;k<=2;k++)frames[k]=Render(k);
        Metrics(2);
        var overview=new byte[960*540*3];
        for(int y=0;y<540;y++)for(int x=0;x<960;x++)for(int c=0;c<3;c++){
            int sum=0;
            for(int v=0;v<4;v++)for(int u=0;u<4;u++)sum+=frames[2][((y*4+v)*W+x*4+u)*3+c];
            overview[(960*y+x)*3+c]=(byte)((sum+8)/16);
        }
        Save(dir+"overview.png",960,540,overview);
        for(int i=3;i+3<args.Length;i+=4)Crop(dir+"strip"+((i-3)/4+1)+".png",Int32.Parse(args[i]),Int32.Parse(args[i+1]),Int32.Parse(args[i+2]),Int32.Parse(args[i+3]));
        if(args[2]=="all" || args[2]=="sdr")Parallel.For(1,3,k=>Save(dir+names[k]+".png",W,H,frames[k]));
        if(args[2]=="all")Parallel.For(1,3,k=>Native(dir+names[k]+"-HDR.png",k));
    }
}
