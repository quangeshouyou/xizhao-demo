// 现场传感器快照（真实 SensorServiceKit 读取，缺失即 available:false 不报错）：
// - 方向（ORIENTATION 已有）、环境光（AMBIENT_LIGHT）、加速度计倾角（ACCELEROMETER → tilt_deg）、
//   气压（BAROMETER）、磁力（MAGNETIC_FIELD，记录强度）；
// - 通过 sensor.getSensorList 探测设备支持；每个传感器独立超时，不可用标记 available:false；
// - 纯函数 tiltDegFromAccel / buildSensorSnapshot / sensorSnapshotToRecord 可离线 Node 自测。
import { sensor } from '@kit.SensorServiceKit';
import { formatDateTime, orientationFromRadians, OrientationDeg } from '../scan/CapturePure';

export interface SensorOrientation {
  azimuth: number;
  pitch: number;
  roll: number;
  available: boolean;
}

export interface AccelReading {
  x: number;
  y: number;
  z: number;
}

export interface SensorSnapshotInput {
  orientation_deg?: OrientationDeg | null;
  ambient_light_lux?: number | null;
  accel?: AccelReading | null;
  pressure_hpa?: number | null;
  magnetic_field_ut?: number | null;
  supported_sensor_ids?: number[];
  now_ms: number;
}

export interface SensorSnapshotData {
  orientation: SensorOrientation;
  ambient_light_lux: number | null;
  ambient_light_available: boolean;
  tilt_deg: number | null;
  accelerometer_available: boolean;
  pressure_hpa: number | null;
  pressure_available: boolean;
  magnetic_field_ut: number | null;
  magnetic_field_available: boolean;
  supported_sensor_ids: number[];
  captured_at: string;
  captured_at_ms: number;
}

function round1(v: number): number {
  return Math.round(v * 10) / 10;
}

/**
 * 加速度计 → 设备相对水平面的倾角（度，0~90）：
 * 静止时加速度计测得重力矢量，tilt = acos(|z| / |g|)；平放≈0°，竖直≈90°。
 * 零向量/非法值返回 0（不产生 NaN）。
 */
export function tiltDegFromAccel(x: number, y: number, z: number): number {
  if (!isFinite(x) || !isFinite(y) || !isFinite(z)) {
    return 0;
  }
  const norm: number = Math.sqrt(x * x + y * y + z * z);
  if (norm < 1e-6) {
    return 0;
  }
  let c: number = Math.abs(z) / norm;
  if (c > 1) {
    c = 1;
  }
  if (c < 0) {
    c = 0;
  }
  return round1(Math.acos(c) * 180 / Math.PI);
}

export function buildSensorSnapshot(input: SensorSnapshotInput): SensorSnapshotData {
  const orient: OrientationDeg | null | undefined = input.orientation_deg;
  const o: SensorOrientation = (orient !== undefined && orient !== null)
    ? { azimuth: orient.azimuth, pitch: orient.pitch, roll: orient.roll, available: true }
    : { azimuth: 0, pitch: 0, roll: 0, available: false };
  const light: number | null | undefined = input.ambient_light_lux;
  const lightOk: boolean = light !== undefined && light !== null && isFinite(light) && light >= 0;
  const accel: AccelReading | null | undefined = input.accel;
  let accelOk: boolean = false;
  let tilt: number | null = null;
  if (accel !== undefined && accel !== null &&
    isFinite(accel.x) && isFinite(accel.y) && isFinite(accel.z)) {
    const norm: number = Math.sqrt(accel.x * accel.x + accel.y * accel.y + accel.z * accel.z);
    if (norm >= 1e-6) {
      accelOk = true;
      tilt = tiltDegFromAccel(accel.x, accel.y, accel.z);
    }
  }
  const press: number | null | undefined = input.pressure_hpa;
  const pressOk: boolean = press !== undefined && press !== null && isFinite(press) && press > 0;
  const mag: number | null | undefined = input.magnetic_field_ut;
  const magOk: boolean = mag !== undefined && mag !== null && isFinite(mag) && mag > 0;
  const supported: number[] = input.supported_sensor_ids !== undefined && input.supported_sensor_ids !== null
    ? input.supported_sensor_ids.slice() : [];
  return {
    orientation: o,
    ambient_light_lux: lightOk ? (light as number) : null,
    ambient_light_available: lightOk,
    tilt_deg: accelOk ? tilt : null,
    accelerometer_available: accelOk,
    pressure_hpa: pressOk ? (press as number) : null,
    pressure_available: pressOk,
    magnetic_field_ut: magOk ? round1(mag as number) : null,
    magnetic_field_available: magOk,
    supported_sensor_ids: supported,
    captured_at: formatDateTime(input.now_ms),
    captured_at_ms: input.now_ms
  };
}

export function formatSensorSummary(d: SensorSnapshotData): string {
  const parts: string[] = [];
  if (d.orientation.available) {
    parts.push(`方向 方位角 ${d.orientation.azimuth.toFixed(1)}° 俯仰 ${d.orientation.pitch.toFixed(1)}° 横滚 ${d.orientation.roll.toFixed(1)}°`);
  } else {
    parts.push('方向不可用');
  }
  if (d.ambient_light_available && d.ambient_light_lux !== null) {
    parts.push(`环境光 ${Math.round(d.ambient_light_lux)} lux`);
  } else {
    parts.push('环境光不可用');
  }
  if (d.accelerometer_available && d.tilt_deg !== null) {
    parts.push(`倾斜 ${d.tilt_deg.toFixed(1)}°`);
  } else {
    parts.push('加速度计不可用');
  }
  if (d.pressure_available && d.pressure_hpa !== null) {
    parts.push(`气压 ${d.pressure_hpa.toFixed(1)} hPa`);
  }
  if (d.magnetic_field_available && d.magnetic_field_ut !== null) {
    parts.push(`磁力 ${d.magnetic_field_ut.toFixed(1)} μT`);
  }
  return parts.join(' · ');
}

/** 转为 meta.environment.sensor 的 JSON 记录（全标量/基础数组） */
export function sensorSnapshotToRecord(d: SensorSnapshotData): Record<string, Object> {
  const orient: Record<string, Object> = {
    'azimuth': d.orientation.azimuth,
    'pitch': d.orientation.pitch,
    'roll': d.orientation.roll,
    'available': d.orientation.available
  };
  const out: Record<string, Object> = {
    'orientation': orient,
    'ambient_light_lux': d.ambient_light_lux !== null ? d.ambient_light_lux : -1,
    'ambient_light_available': d.ambient_light_available,
    'tilt_deg': d.tilt_deg !== null ? d.tilt_deg : -1,
    'accelerometer_available': d.accelerometer_available,
    'pressure_hpa': d.pressure_hpa !== null ? d.pressure_hpa : -1,
    'pressure_available': d.pressure_available,
    'magnetic_field_ut': d.magnetic_field_ut !== null ? d.magnetic_field_ut : -1,
    'magnetic_field_available': d.magnetic_field_available,
    'captured_at': d.captured_at,
    'captured_at_ms': d.captured_at_ms
  };
  return out;
}

function onceValue<T>(register: (cb: (v: T) => void) => void, timeoutMs: number): Promise<T | null> {
  return new Promise<T | null>((resolve): void => {
    let done: boolean = false;
    const timer: number = setTimeout((): void => {
      if (!done) {
        done = true;
        resolve(null);
      }
    }, timeoutMs);
    try {
      register((v: T): void => {
        if (done) {
          return;
        }
        done = true;
        clearTimeout(timer);
        resolve(v);
      });
    } catch (e) {
      if (!done) {
        done = true;
        clearTimeout(timer);
        resolve(null);
      }
    }
  });
}

const SENSOR_TIMEOUT_MS: number = 1500;

export class SensorSnapshotManager {
  private cached: SensorSnapshotData | null = null;
  private inflight: Promise<SensorSnapshotData> | null = null;

  getCached(): SensorSnapshotData | null {
    return this.cached;
  }

  async refresh(): Promise<SensorSnapshotData> {
    if (this.inflight !== null) {
      return this.inflight;
    }
    const p: Promise<SensorSnapshotData> = this.doRefresh();
    this.inflight = p;
    try {
      const d: SensorSnapshotData = await p;
      this.cached = d;
      return d;
    } finally {
      this.inflight = null;
    }
  }

  private async doRefresh(): Promise<SensorSnapshotData> {
    let supported: number[] = [];
    let listOk: boolean = false;
    try {
      const list: sensor.Sensor[] = await sensor.getSensorList();
      const ids: number[] = [];
      for (const s of list) {
        if (ids.indexOf(s.sensorId) < 0) {
          ids.push(s.sensorId);
        }
      }
      supported = ids;
      listOk = true;
    } catch (e) {
      listOk = false;
    }
    const supports = (id: number): boolean => {
      if (!listOk) {
        return true; // getSensorList 失败时逐个直接探测
      }
      return supported.indexOf(id) >= 0;
    };

    // 并行发起，每个独立超时，互不阻塞
    const pOrient: Promise<OrientationDeg | null> = supports(sensor.SensorId.ORIENTATION)
      ? onceValue<OrientationDeg>((cb: (v: OrientationDeg) => void): void => {
        sensor.once(sensor.SensorId.ORIENTATION, (data: sensor.OrientationResponse): void => {
          cb(orientationFromRadians(data.alpha, data.beta, data.gamma));
        });
      }, SENSOR_TIMEOUT_MS)
      : Promise.resolve<OrientationDeg | null>(null);

    const pLight: Promise<number | null> = supports(sensor.SensorId.AMBIENT_LIGHT)
      ? onceValue<number>((cb: (v: number) => void): void => {
        sensor.once(sensor.SensorId.AMBIENT_LIGHT, (data: sensor.LightResponse): void => {
          cb(data.intensity);
        });
      }, SENSOR_TIMEOUT_MS)
      : Promise.resolve<number | null>(null);

    const pAccel: Promise<AccelReading | null> = supports(sensor.SensorId.ACCELEROMETER)
      ? onceValue<AccelReading>((cb: (v: AccelReading) => void): void => {
        sensor.once(sensor.SensorId.ACCELEROMETER, (data: sensor.AccelerometerResponse): void => {
          cb({ x: data.x, y: data.y, z: data.z });
        });
      }, SENSOR_TIMEOUT_MS)
      : Promise.resolve<AccelReading | null>(null);

    const pPressure: Promise<number | null> = supports(sensor.SensorId.BAROMETER)
      ? onceValue<number>((cb: (v: number) => void): void => {
        sensor.once(sensor.SensorId.BAROMETER, (data: sensor.BarometerResponse): void => {
          cb(data.pressure);
        });
      }, SENSOR_TIMEOUT_MS)
      : Promise.resolve<number | null>(null);

    const pMag: Promise<number | null> = supports(sensor.SensorId.MAGNETIC_FIELD)
      ? onceValue<number>((cb: (v: number) => void): void => {
        sensor.once(sensor.SensorId.MAGNETIC_FIELD, (data: sensor.MagneticFieldResponse): void => {
          const mag: number = Math.sqrt(data.x * data.x + data.y * data.y + data.z * data.z);
          cb(mag);
        });
      }, SENSOR_TIMEOUT_MS)
      : Promise.resolve<number | null>(null);

    let orient: OrientationDeg | null = null;
    let light: number | null = null;
    let accel: AccelReading | null = null;
    let pressure: number | null = null;
    let mag: number | null = null;
    try { orient = await pOrient; } catch (e) { orient = null; }
    try { light = await pLight; } catch (e) { light = null; }
    try { accel = await pAccel; } catch (e) { accel = null; }
    try { pressure = await pPressure; } catch (e) { pressure = null; }
    try { mag = await pMag; } catch (e) { mag = null; }

    const input: SensorSnapshotInput = {
      orientation_deg: orient,
      ambient_light_lux: light,
      accel: accel,
      pressure_hpa: pressure,
      magnetic_field_ut: mag,
      supported_sensor_ids: supported,
      now_ms: Date.now()
    };
    return buildSensorSnapshot(input);
  }
}

export const sensorSnapshot: SensorSnapshotManager = new SensorSnapshotManager();
