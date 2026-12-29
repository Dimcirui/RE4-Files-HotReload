from PIL import Image, ImageDraw, ImageFont
S=2; W,H=1600*S,900*S
im=Image.new('RGB',(W,H),'black'); d=ImageDraw.Draw(im)
def font(sz,name):
    f=ImageFont.truetype(r'C:\Windows\Fonts\bahnschrift.ttf',sz*S); f.set_variation_by_name(name); return f
def tracked(y,text,f,gap,fill='white'):
    w=sum(f.getlength(c) for c in text)+gap*S*(len(text)-1); x=(W-w)/2; x0=x
    for c in text: d.text((x,y*S),c,font=f,fill=fill,anchor='ls'); x+=f.getlength(c)+gap*S
    return x0,x-gap*S
a,b=tracked(498,'HOT RELOAD',font(176,'Bold'),6)
tracked(622,'UPDATE MOD FILES WITHOUT RESTARTING',font(36,'Light'),11)
tracked(310,'RESIDENT EVIL 4',font(38,'Light'),18)
y=540*S; d.rectangle((a,y,b,y+5*S),fill='white')
im.resize((1600,900),Image.LANCZOS).save(__import__('os').path.join(__import__('os').path.dirname(__file__),'..','assets','cover.jpg'),quality=95,subsampling=0)
print((a/S,b/S))
