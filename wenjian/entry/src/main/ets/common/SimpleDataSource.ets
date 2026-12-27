// 通用列表数据源：包装数组供 LazyForEach 使用。
// 约定每次数据变化通过 setData 整体替换并通知 onDataReloaded，
// 由 LazyForEach 配合稳定的 key 生成器复用未变化的列表项，避免全量重建。
export class SimpleDataSource<T> implements IDataSource {
  private data: T[] = [];
  private listeners: DataChangeListener[] = [];

  constructor(initial?: T[]) {
    if (initial !== undefined) {
      this.data = initial;
    }
  }

  totalCount(): number {
    return this.data.length;
  }

  getData(index: number): T {
    return this.data[index];
  }

  registerDataChangeListener(listener: DataChangeListener): void {
    if (this.listeners.indexOf(listener) < 0) {
      this.listeners.push(listener);
    }
  }

  unregisterDataChangeListener(listener: DataChangeListener): void {
    const idx: number = this.listeners.indexOf(listener);
    if (idx >= 0) {
      this.listeners.splice(idx, 1);
    }
  }

  /** 整体替换数据并通知所有监听者重新加载 */
  setData(items: T[]): void {
    this.data = items;
    this.notifyReload();
  }

  /** 清空数据并通知 */
  clear(): void {
    this.data = [];
    this.notifyReload();
  }

  /** 读取当前快照（只读使用） */
  snapshot(): T[] {
    return this.data;
  }

  private notifyReload(): void {
    // 复制监听者快照，避免通知过程中注册/注销导致遍历异常
    const list: DataChangeListener[] = this.listeners.slice();
    for (let i: number = 0; i < list.length; i++) {
      list[i].onDataReloaded();
    }
  }
}
