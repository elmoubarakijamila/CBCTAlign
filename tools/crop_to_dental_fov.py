import json,sys,SimpleITK as sitk
nii,js,out=sys.argv[1:4]
img=sitk.ReadImage(nii); N=img.GetSize()
m=json.load(open(js))["markups"][0]
p=[c["position"] for c in m["controlPoints"] if c["label"].strip().upper()=="ANS"][0]
ans=(p[0],p[1],p[2]) if m.get("coordinateSystem","LPS").upper()=="LPS" else (-p[0],-p[1],p[2])
lo=[ans[i]-o for i,o in enumerate((41.2,21.25,30.25))]
hi=[lo[i]+b for i,b in enumerate((82.8,82.8,49.8))]
a=img.TransformPhysicalPointToContinuousIndex(lo); b=img.TransformPhysicalPointToContinuousIndex(hi)
s=[max(0,min(int(round(min(a[i],b[i]))),N[i]-1)) for i in range(3)]
e=[min(int(round(max(a[i],b[i]))),N[i]) for i in range(3)]
c=img[s[0]:e[0],s[1]:e[1],s[2]:e[2]]
sitk.WriteImage(c,out,True)
print(out,"size",c.GetSize(),"origin",[round(v,2) for v in c.GetOrigin()],"ANS",[round(v,2) for v in ans])
