import cv2, numpy as np, os, glob

det = cv2.FaceDetectorYN.create("face_detection_yunet_2023mar.onnx", "", (320,320), 0.85, 0.3, 5000)
rec = cv2.FaceRecognizerSF.create("face_recognition_sface_2021dec.onnx", "")

names, feats = [], []
for path in glob.glob("known/*/*.jpg") + glob.glob("known/*/*.jpeg") + glob.glob("known/*/*.png"):
    img = cv2.imread(path)
    if img is None: continue
    
    # --- НОВЫЙ КОД: Уменьшаем фото, чтобы нейросеть увидела лицо ---
    h, w = img.shape[:2]
    if max(h, w) > 640:
        scale = 640.0 / max(h, w)
        img = cv2.resize(img, (int(w * scale), int(h * scale)))
        h, w = img.shape[:2]
    # -------------------------------------------------------------
    
    det.setInputSize((w, h))
    _, faces = det.detect(img)
    if faces is None:
        print("Нет лица на фото:", path)
        continue
    aligned = rec.alignCrop(img, faces[0][:-1])
    feats.append(rec.feature(aligned)[0])
    names.append(os.path.basename(os.path.dirname(path)))

np.savez("known.npz", names=np.array(names), feats=np.array(feats, dtype=np.float32))
print(f"Сохранено {len(names)} векторов. Успешно обработаны фото для: {sorted(set(names))}")