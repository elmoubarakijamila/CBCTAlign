import sys,json,numpy as np,SimpleITK as sitk
seg,label,out,name=sys.argv[1],int(sys.argv[2]),sys.argv[3],sys.argv[4]
im=sitk.ReadImage(seg); a=sitk.GetArrayFromImage(im)
idx=np.argwhere(a==label)
if not len(idx): sys.exit("label %d absent de %s"%(label,seg))
k,j,i=idx.mean(axis=0)
p=im.TransformContinuousIndexToPhysicalPoint((float(i),float(j),float(k)))
json.dump({"@schema":"https://raw.githubusercontent.com/slicer/slicer/master/Modules/Loadable/Markups/Resources/Schema/markups-schema-v1.0.3.json",
 "markups":[{"type":"Fiducial","coordinateSystem":"LPS",
 "controlPoints":[{"id":"1","label":name,"position":list(p)}]}]},open(out,"w"),indent=2)
print(out,name,[round(v,2) for v in p],"voxels:",len(idx))
