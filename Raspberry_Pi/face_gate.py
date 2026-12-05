import cv2, numpy as np, time, threading, urllib.request, os, datetime

SNAP_URL = "http://192.168.4.2/photo"  # одиночный кадр — не держит однопоточный сервер ESP32
SNAP_INTERVAL = 0.3  # как часто забирать кадр, сек
KNOWN_DB   = "known.npz"
SNAP_DIR   = "snapshots"
DETECT_EVERY      = 3
FRAME_DOWNSCALE_W = 640
SCORE_THRESHOLD   = 0.90  # Строже ищем лицо (отсекаем мусор)
COSINE_THRESHOLD  = 0.40  # Строже сравниваем (чтобы чужие не проходили)
COOLDOWN_SEC      = 30

os.makedirs(SNAP_DIR, exist_ok=True)
db = np.load(KNOWN_DB)
names_db, feats_db = list(db["names"]), db["feats"]

det = cv2.FaceDetectorYN.create("face_detection_yunet_2023mar.onnx", "", (320,320),
                                SCORE_THRESHOLD, 0.3, 5000)
rec = cv2.FaceRecognizerSF.create("face_recognition_sface_2021dec.onnx", "")

class SnapshotCam:
    """Раз в SNAP_INTERVAL забирает одиночный JPEG с /photo.
    Соединение короткое — сервер ESP32 освобождается сразу,
    телефон и другие клиенты не блокируются."""
    def __init__(self, url):
        self.url = url
        self.lock = threading.Lock()
        self.frame = None
        threading.Thread(target=self._reader, daemon=True).start()

    def _reader(self):
        while True:
            try:
                with urllib.request.urlopen(self.url, timeout=5) as r:
                    data = r.read()
                f = cv2.imdecode(np.frombuffer(data, np.uint8), cv2.IMREAD_COLOR)
                if f is not None:
                    with self.lock:
                        self.frame = f
            except Exception as e:
                print(f"[CAM] ошибка снимка: {e}")
            time.sleep(SNAP_INTERVAL)

    def read(self):
        with self.lock:
            return self.frame.copy() if self.frame is not None else None

P4_OPEN_URL = "http://192.168.4.3/face_recognized"

def notify(name, snapshot_path):
    ts = datetime.datetime.now().strftime("%H:%M:%S")
    if name:
        print(f"[{ts}] УЗНАН: {name}  ({snapshot_path})")
        try:
            urllib.request.urlopen(P4_OPEN_URL, timeout=5)
            print(f"[{ts}] Команда на P4 отправлена")
        except Exception as e:
            print(f"[{ts}] ОШИБКА отправки на P4: {e}")
    else:
        print(f"[{ts}] НЕИЗВЕСТНЫЙ  ({snapshot_path})")
last_seen = {}
cam = SnapshotCam(SNAP_URL)
n = 0
print("Смотрю в камеру... Нажми Ctrl+C для выхода.")
while True:
    frame = cam.read()
    if frame is None: time.sleep(0.05); continue
    n += 1
    if n % DETECT_EVERY: continue
    if frame.shape[0] < 100 or frame.shape[1] < 100:
        continue

    scale = FRAME_DOWNSCALE_W / frame.shape[1]
    small = cv2.resize(frame, (FRAME_DOWNSCALE_W, int(frame.shape[0]*scale)))
    det.setInputSize((small.shape[1], small.shape[0]))
    _, faces = det.detect(small)
    if faces is None: continue

    for face in faces:
        # Проверяем размер лица: если оно слишком маленькое (меньше 60x60 пикселей) — игнорируем
        if face[2] < 60 or face[3] < 60:
            continue

        aligned = rec.alignCrop(small, face[:-1])
        if aligned is None:
            continue
            
        emb = rec.feature(aligned)[0]       
        best_name, best_sim = None, -1.0
        for nm, f in zip(names_db, feats_db):
            sim = float(np.dot(emb, f) / (np.linalg.norm(emb)*np.linalg.norm(f) + 1e-9))
            if sim > best_sim: best_sim, best_name = sim, nm
        if best_sim < COSINE_THRESHOLD: best_name, best_sim = None, best_sim

        label = best_name if best_name else "unknown"
        now = time.time()
        if now - last_seen.get(label, 0) > COOLDOWN_SEC:
            last_seen[label] = now
            snap = os.path.join(SNAP_DIR, f"{datetime.datetime.now().strftime('%Y%m%d_%H%M%S')}_{label}_{best_sim:.2f}.jpg")
            cv2.imwrite(snap, small)
            notify(label, snap)
