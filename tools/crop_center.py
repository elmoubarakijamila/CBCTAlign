import sys, SimpleITK as sitk
nii,out=sys.argv[1],sys.argv[2]
box=(82.8,82.8,49.8)
img=sitk.ReadImage(nii); N=img.GetSize(); sp=img.GetSpacing(); o=img.GetOrigin()
ctr=[o[i]+0.5*N[i]*sp[i] for i in range(3)]
lo=[ctr[i]-box[i]/2 for i in range(3)]; hi=[ctr[i]+box[i]/2 for i in range(3)]
a=img.TransformPhysicalPointToContinuousIndex(lo); b=img.TransformPhysicalPointToContinuousIndex(hi)
s=[max(0,min(int(round(min(a[i],b[i]))),N[i]-1)) for i in range(3)]
e=[min(int(round(max(a[i],b[i]))),N[i]) for i in range(3)]
c=img[s[0]:e[0],s[1]:e[1],s[2]:e[2]]
sitk.WriteImage(c,out,True)
oo=c.GetOrigin(); ss=c.GetSize()
print(out,"size",ss,"FOV=[%.1f %.1f %.1f]"%tuple(ss[i]*sp[i] for i in range(3)))
for ax,i in zip("xyz",range(3)):
    print("  etendue LPS %s : [%.2f, %.2f]"%(ax,oo[i],oo[i]+ss[i]*sp[i]))
