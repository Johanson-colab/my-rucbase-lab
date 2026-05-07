# Rucbase-Lab1 存储管理实验报告

## 实验概述

本实验实现数据库存储系统的缓冲池管理器，包括三个子任务：
- Task 1.1 磁盘存储管理器 (10分)
- Task 1.2 缓冲池替换策略 (20分)
- Task 1.3 缓冲池管理器 (40分)

---

## Task 1.1 磁盘存储管理器

### 1.1.1 设计目标

`DiskManager` 类负责对磁盘文件进行读写操作，管理文件的创建、打开、关闭和删除，以及为文件分配页面编号。

### 1.1.2 核心数据结构

```cpp
// 路径到文件描述符的映射
std::unordered_map<std::string, int> path2fd_;
// 文件描述符到路径的映射
std::unordered_map<int, std::string> fd2path_;
// 每个文件的已分配页面数
std::atomic<page_id_t> fd2pageno_[MAX_FD];
```

### 1.1.3 关键实现

**页面读写 (write_page / read_page)**

```cpp
void DiskManager::write_page(int fd, page_id_t page_no, const char *offset, int num_bytes) {
    // 通过 lseek 定位到页面起始位置
    // 页面偏移量 = page_no * PAGE_SIZE
    off_t pos = lseek(fd, page_no * PAGE_SIZE, SEEK_SET);
    if (pos < 0) {
        throw UnixError();
    }
    // 调用 write 写入数据
    ssize_t bytes_write = write(fd, offset, num_bytes);
    if (bytes_write != num_bytes) {
        throw InternalError("DiskManager::write_page Error");
    }
}
```

关键点：`(fd, page_no)` 可以唯一定位磁盘文件中的指定页面，通过 `page_no * PAGE_SIZE` 计算该页在文件中的字节偏移量。

**页面分配 (allocate_page)**

```cpp
page_id_t DiskManager::allocate_page(int fd) {
    // 简单的自增分配策略
    assert(fd >= 0 && fd < MAX_FD);
    return fd2pageno_[fd]++;
}
```

采用自增分配，每分配一个页面，计数器加1。

**文件操作**

```cpp
void DiskManager::create_file(const std::string &path) {
    if (is_file(path)) {
        throw FileExistsError(path);  // 不能重复创建
    }
    int fd = open(path.c_str(), O_CREAT | O_EXCL | O_RDWR, 0666);
    if (fd < 0) {
        throw UnixError();
    }
    close(fd);  // 创建后立即关闭
}

int DiskManager::open_file(const std::string &path) {
    if (!is_file(path)) {
        throw FileNotFoundError(path);
    }
    if (path2fd_.count(path)) {
        throw FileNotClosedError(path);  // 不能重复打开
    }
    int fd = open(path.c_str(), O_RDWR);
    path2fd_[path] = fd;
    fd2path_[fd] = path;
    return fd;
}

void DiskManager::close_file(int fd) {
    if (!fd2path_.count(fd)) {
        throw FileNotOpenError(fd);
    }
    close(fd);
    std::string path = fd2path_[fd];
    fd2path_.erase(fd);
    path2fd_.erase(path);
}
```

### 1.1.4 验证

```bash
cd /root/rucbase-lab/build
make disk_manager_test
./bin/disk_manager_test
```

---

## Task 1.2 缓冲池替换策略

### 1.2.1 设计目标

实现 LRU (Least Recently Used) 替换策略，当缓冲池需要淘汰页面时，选择最久未使用的页面进行淘汰。

### 1.2.2 核心数据结构

```cpp
std::list<frame_id_t> LRUlist_;     // 双向链表，存储 unpinned frames
// 首部表示最近被访问，尾部是最久未使用的
std::unordered_map<frame_id_t, std::list<frame_id_t>::iterator> LRUhash_;
// 快速查找 frame_id 在链表中的位置
size_t max_size_;  // 最大容量
```

### 1.2.3 LRU 算法实现

**victim() - 淘汰页面**

```cpp
bool LRUReplacer::victim(frame_id_t *frame_id) {
    std::scoped_lock lock{latch_};

    if (LRUlist_.empty()) {
        return false;
    }

    // 从链表尾部选择victim（最久未使用的）
    *frame_id = LRUlist_.back();
    LRUlist_.pop_back();
    LRUhash_.erase(*frame_id);

    return true;
}
```

**pin() - 固定页面**

```cpp
void LRUReplacer::pin(frame_id_t frame_id) {
    std::scoped_lock lock{latch_};

    // 如果页面在LRU列表中，将其移除（因为正在被使用，不能被淘汰）
    if (LRUhash_.find(frame_id) != LRUhash_.end()) {
        LRUlist_.erase(LRUhash_[frame_id]);
        LRUhash_.erase(frame_id);
    }
}
```

**unpin() - 取消固定页面**

```cpp
void LRUReplacer::unpin(frame_id_t frame_id) {
    std::scoped_lock lock{latch_};

    // 新 unpinned 的页面加到链表首部（最近被访问）
    if (LRUhash_.find(frame_id) == LRUhash_.end()) {
        LRUlist_.push_front(frame_id);
        LRUhash_[frame_id] = LRUlist_.begin();
    }
}
```

### 1.2.4 LRU 工作原理图解

```
初始状态：LRUlist = [3, 1, 4]  (3是最近访问，4是最久未用)

unpin(2)后：LRUlist = [2, 3, 1, 4]
            LRUhash = {2->begin, 3->next, 1->next, 4->end}

victim()调用后：
- 选择尾部4作为victim
- LRUlist = [2, 3, 1]
- 返回frame_id = 4
```

### 1.2.5 验证

```bash
cd /root/rucbase-lab/build
make lru_replacer_test
./bin/lru_replacer_test
```

---

## Task 1.3 缓冲池管理器

### 1.3.1 设计目标

`BufferPoolManager` 管理缓冲池中的页面，负责：
1. 将磁盘页面加载到内存
2. 管理页面在内存中的表示
3. 处理页面置换（淘汰脏页写回磁盘）

### 1.3.2 核心数据结构

```cpp
size_t pool_size_;  // 缓冲池容量（帧数）
Page *pages_;  // 连续内存空间，存储所有页面
std::unordered_map<PageId, frame_id_t, PageIdHash> page_table_;  // 页表
std::list<frame_id_t> free_list_;  // 空闲帧链表
DiskManager *disk_manager_;
Replacer *replacer_;  // LRU替换策略
std::mutex latch_;  // 并发控制
```

### 1.3.3 关键实现

**find_victim_page() - 寻找淘汰页**

```cpp
bool BufferPoolManager::find_victim_page(frame_id_t *frame_id) {
    // 优先从空闲链表获取
    if (!free_list_.empty()) {
        *frame_id = free_list_.front();
        free_list_.pop_front();
        return true;
    }
    // 空闲链表为空，使用LRU策略
    return replacer_->victim(frame_id);
}
```

**fetch_page() - 获取页面**

```cpp
Page *BufferPoolManager::fetch_page(PageId page_id) {
    std::lock_guard<std::mutex> latch_guard(latch_);

    // 1. 检查页表，页面是否已在缓冲池中
    auto it = page_table_.find(page_id);
    if (it != page_table_.end()) {
        frame_id_t frame_id = it->second;
        pages_[frame_id].pin_count_++;
        replacer_->pin(frame_id);  // 标记为不可淘汰
        return &pages_[frame_id];
    }

    // 2. 页面不在缓冲池，需要从磁盘加载
    frame_id_t frame_id;
    if (!find_victim_page(&frame_id)) {
        return nullptr;  // 缓冲池已满且所有页面都在使用
    }

    // 3. 如果victim页是脏页，写回磁盘
    Page &victim_page = pages_[frame_id];
    if (victim_page.is_dirty_) {
        disk_manager_->write_page(victim_page.id_.fd, victim_page.id_.page_no,
                                   victim_page.get_data(), PAGE_SIZE);
        victim_page.is_dirty_ = false;
    }

    // 4. 从磁盘读取目标页面
    page_table_.erase(victim_page.id_);
    page_table_[page_id] = frame_id;

    victim_page.id_ = page_id;
    disk_manager_->read_page(page_id.fd, page_id.page_no, victim_page.get_data(), PAGE_SIZE);
    victim_page.pin_count_ = 1;
    victim_page.is_dirty_ = false;
    replacer_->pin(frame_id);

    return &victim_page;
}
```

**new_page() - 创建新页面**

```cpp
Page *BufferPoolManager::new_page(PageId *page_id) {
    std::lock_guard<std::mutex> latch_guard(latch_);

    // 1. 为新页面分配磁盘编号
    page_id->page_no = disk_manager_->allocate_page(page_id->fd);

    frame_id_t frame_id;
    Page &victim_page = pages_[frame_id];

    // 2. 从空闲链表或LRU获取一个帧
    if (!free_list_.empty()) {
        frame_id = free_list_.front();
        free_list_.pop_front();

        if (victim_page.id_.page_no != INVALID_PAGE_ID) {
            page_table_.erase(victim_page.id_);
        }
    } else {
        if (!replacer_->victim(&frame_id)) {
            return nullptr;  // 无法获取帧
        }

        // 处理被淘汰的页面
        if (victim_page.is_dirty_) {
            disk_manager_->write_page(victim_page.id_.fd, victim_page.id_.page_no,
                                       victim_page.get_data(), PAGE_SIZE);
            victim_page.is_dirty_ = false;
        }
        page_table_.erase(victim_page.id_);
    }

    // 3. 初始化新页面
    Page &new_page = pages_[frame_id];
    new_page.id_ = *page_id;
    new_page.reset_memory();      // 清零内存
    new_page.pin_count_ = 1;      // 被引用，计数为1
    new_page.is_dirty_ = false;
    page_table_[*page_id] = frame_id;

    return &new_page;
}
```

**unpin_page() - 取消固定页面**

```cpp
bool BufferPoolManager::unpin_page(PageId page_id, bool is_dirty) {
    std::lock_guard<std::mutex> latch_guard(latch_);

    auto it = page_table_.find(page_id);
    if (it == page_table_.end()) {
        return true;  // 页面不在缓冲池
    }

    frame_id_t frame_id = it->second;
    Page &page = pages_[frame_id];

    if (page.pin_count_ > 0) {
        page.pin_count_--;
        if (is_dirty) {
            page.is_dirty_ = true;  // 标记为脏
        }
        if (page.pin_count_ == 0) {
            replacer_->unpin(frame_id);  // 可被淘汰
        }
        return true;
    }

    return true;
}
```

**flush_page() - 刷新页面到磁盘**

```cpp
bool BufferPoolManager::flush_page(PageId page_id) {
    std::lock_guard<std::mutex> latch_guard(latch_);

    auto it = page_table_.find(page_id);
    if (it == page_table_.end()) {
        return false;
    }

    frame_id_t frame_id = it->second;
    Page &page = pages_[frame_id];
    // 强制写回，不考虑脏标志
    disk_manager_->write_page(page_id.fd, page_id.page_no, page.get_data(), PAGE_SIZE);
    page.is_dirty_ = false;
    return true;
}
```

### 1.3.4 页面生命周期图解

```
页面请求流程：

1. fetch_page(page_id)
   │
   ├─> 页表命中？
   │   ├─ Yes: pin_count++, 返回页面
   │   └─ No: 继续
   │
   ├─> find_victim_page()
   │   ├─ free_list非空？取出一个frame
   │   └─ 否则调用LRU.victim()
   │
   ├─> victim是脏页？写回磁盘
   │
   ├─> 读入目标页面到frame
   │
   └─> pin_count=1, 更新页表, 返回页面

页面置换时机：
- 缓冲池满 + 需要加载新页面
- 调用LRU策略选择victim
- victim是脏页则写回磁盘
```

### 1.3.5 验证

```bash
cd /root/rucbase-lab/build
make buffer_pool_manager_test
./bin/buffer_pool_manager_test
```

---

## 实验结果

| 任务 | 测试文件 | 分值 | 结果 |
|------|----------|------|------|
| Task 1.1 磁盘存储管理器 | disk_manager_test | 10分 | ✅ 通过 |
| Task 1.2 缓冲池替换策略 | lru_replacer_test | 20分 | ✅ 通过 |
| Task 1.3 缓冲池管理器 | buffer_pool_manager_test | 40分 | ✅ 通过 |
| **总计** | | **70分** | **✅ 全部通过** |

---

## 关键设计要点总结

1. **磁盘管理**：通过 `lseek` 定位页面位置，使用原子计数器分配页面编号

2. **LRU 策略**：双向链表 + 哈希表实现 O(1) 的 pin/unpin/victim 操作

3. **缓冲池管理**：
   - 使用 mutex 实现并发控制
   - 页表维护 PageId -> frame_id 映射
   - free_list 优先于 LRU 策略
   - 脏页淘汰前必须写回磁盘

4. **引用计数**：pin_count 管理页面被引用情况，0时才能被淘汰