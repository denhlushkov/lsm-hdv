# Design Document: Embedded LSM-Tree Key-Value Storage Engine

## Метадані проєкту

- **Проєкт**: lsm-hdv (робоча назва)
- **Тип документа**: Архітектурний дизайн-документ і стратегія комплексного тестування ПЗ
- **Статус**: Реалізовано (M0–M5), див. розділ 9
- **Мова і стандарт**: C++20 (без зовнішніх бібліотек часу виконання чи СУБД)
- **Специфікація / Оракули**: Алгоритмічна модель LSM-Tree (Patrick O'Neil et al., 1996), власний блочний формат у стилі LevelDB (не читається LevelDB/RocksDB і не сумісний з ними, див. 9.2); оракули: in-memory модель на базі `std::map` (RocksDB як оракул не використано, див. 9.7).
- **Цільові метрики**: Алгоритмічне ядро ≥ 3 500 рядків коду (без урахування тестів і бенчмарків); Branch Coverage ядра ≥ 90%; Mutation Score ≥ 80% (для підсистем SkipList, SSTable, WAL, Compaction ≥ 85%).

---

## 1. Мета та опис проєкту

Проєкт є розробкою автономної вбудованої бібліотеки (Embedded Key-Value Storage Engine) мовою C++20, що реалізує парадигму Log-Structured Merge-tree (LSM).

Основна інженерна мета — забезпечення високої пропускної спроможності послідовного запису (high write-throughput) шляхом трансформації випадкових дискових операцій у послідовний асинхронний I/O потік (Append-Only WAL та незмінні SSTable файли).

Бібліотека компілюється як статична/динамічна бібліотека без сторонніх рантайм-залежностей і надає C++ API із семантикою get/put/delete/scan та гарантіями стійкості (Durability).

Проєкт проєктується з акцентом на комплексну верифікацію коректності: математичні інваріанти, Property-based тестування, фазинг бінарних парсерів та LLVM-мутаційне тестування граничних умов.

---

## 2. Межі проєкту (Scope & MVP)

### 2.1. Входить до MVP (In Scope)

1. **Write-Ahead Log (WAL)**:
   - Бінарне append-only логування операцій до їх фіксації в оперативній пам'яті.
   - Формат (розділ 4.1): заголовок файлу з magic і версією; запис — CRC32 запису, тип операції (Put/Delete), довжина ключа (`uint32`), довжина значення (`uint32`), CRC32 заголовка, корисне навантаження.
   - Механізм Crash Recovery Replay: послідовне відновлення стану після апаратного перезапуску або збою процесу. Обрізаний кінець журналу (torn write) коректно завершує replay; пошкоджений запис усередині журналу — `Open` повертає `Status::Corruption` і не змінює жодного файлу (9.2).
2. **MemTable (Concurrent SkipList)**:
   - Власна реалізація SkipList із підтримкою ймовірнісного розподілу висоти вузлів (параметр *p* = 0.25, MaxLevel = 16).
   - Підтримка операцій `Put`, `Get`, `Delete` (маркери Tombstone) та двонаправлених ітераторів.
   - Політика заповнення (поріг пам'яті 4 МБ): переведення активної MemTable в Immutable MemTable з ініціалізацією фонового скидання на диск (Flush).
3. **SSTable Storage & Block Encoding (Sorted String Table)**:
   - Незмінні (Immutable) файли на диску з Data Blocks цільового розміру 4 КБ (блок закривається, щойно його розмір досягає цілі, тож він буває трохи більшим, а одне велике значення дає один великий блок) та Index Block.
   - Префіксне стиснення / Delta Encoding для ключів всередині блоків даних для мінімізації розміру.
   - **Bloom Filter**: власний бітовий фільтр для кожного SSTable файлу з *k* хеш-функціями для відсікання зайвих звернень до диска з ймовірністю хибнопозитивного спрацьовування < 1%.
   - **Block Cache**: LRU-кеш нестиснених блоків у пам'яті для оптимізації частих читань.
4. **Compaction Engine (Дворівневе злиття)**:
   - Фонова дворівнева (Level 0 → Level 1) компакція на базі алгоритму K-way Merge (пріоритетна черга з мінімальним елементом `std::priority_queue`).
   - Фізичне видалення застарілих версій ключів; Tombstone видаляється лише там, де під ним не може залишитися старішої версії ключа (на останньому рівні, 9.2).
5. **Public Engine API**:
   - Методи: `Open(path, Options, &db)`, `Close()`, `Put(key, value)`, `Status Get(key, std::string* value)` (`NotFound`, якщо ключа немає), `Delete(key)`, `NewIterator()` / `Scan(start_key, end_key)` з діапазоном `[start_key, end_key)`, `Sync()`. Ключі та значення передаються як `std::string_view` (розділ 5).

### 2.2. Поза межами проєкту (Out of Scope)

- Мережеві протоколи, RPC, клієнт-серверна архітектура або сокети.
- Мова запитів SQL, вторинні індекси, схеми таблиць та реляційні зв'язки.
- Розподілений консенсус (Raft / Paxos) та шардування між вузлами.
- Багатоверсійне управління транзакціями (MVCC) зі знімками (Snapshot Isolation) поза межами читання актуальної версії.

### 2.3. Модель конкурентності та безпека потоків (Thread Safety Contract)

- **Багатопотоковий доступ до StorageEngine (Single-Writer / Multiple-Readers або Thread-Safe Facade):**
  - `Put`, `Delete`: потокобезпечні (Thread-safe). Захищаються внутрішнім м'ютексом на рівні запису в WAL та заміни активної MemTable. Завдяки Concurrent SkipList операції запису в пам'ять можуть бути lock-free або fine-grained locked, проте послідовність у WAL синхронізується для забезпечення лінеаризованого порядку транзакцій.
  - `Get` та ітератори: беруть внутрішній м'ютекс лише на час закріплення (pin) поточних MemTable, Immutable MemTable і версії списку файлів (`shared_ptr`), а далі читають без блокувань і ніколи не чекають на письменників чи фонову роботу. Читання з MemTable та SSTables є потокобезпечним для будь-якої кількості потоків.
  - MemTable заморожує (робить Immutable) лише письменник, під тим самим м'ютексом, під яким пише в неї, тож запис і заморожування не перетинаються.
- **Фонові потоки рушія:**
  - Один фоновий потік виконує по черзі і Flush (скидання Immutable MemTable у L0 SSTable), і Compaction (злиття L0 → L1 за алгоритмом K-way Merge); flush має пріоритет. Читачі й письменники координуються з ним через версіонування списку активних файлів (`Version` за `shared_ptr` + журнал змін MANIFEST).

---

## 3. Архітектура та життєвий цикл даних

### 3.1. Конвеєр запису (Write Pipeline)

1. Користувач викликає `db.Put(key, value)` або `db.Delete(key)`.
2. Запис серіалізується, розраховується контрольна сума CRC32, і він додається в кінець поточного файлу WAL (`NNNNNN.log`) з опційним викликом `fsync`.
3. Запис додається до in-memory структури `MemTable` (SkipList).
4. Якщо розмір `MemTable` перевищує `options.write_buffer_size`:
   - Поточна `MemTable` позначається як `Immutable MemTable`.
   - Створюється нова активна `MemTable` та новий WAL-файл.
   - Фоновий потік скидає `Immutable MemTable` у новий файл `.sst` нульового рівня (Level 0), будуючи Index Block та Bloom Filter, і записує новий файл у MANIFEST; старий WAL після цього видаляється.

### 3.2. Конвеєр читання (Read Pipeline)

1. Пошук ключа в активній `MemTable`. Якщо знайдено — повернення значення (або `NotFound`, якщо Tombstone).
2. Пошук в `Immutable MemTable` (якщо вона очікує на скидання).
3. Пошук у SSTable файлах від найновішого до найстарішого:
   - Перевірка входження ключа у `BloomFilter` SSTable-файлу (якщо 0 — файл пропускається).
   - Бінарний пошук у завантаженому `IndexBlock` для знаходження зміщення (offset) потрібного блоку даних.
   - Звернення до `LRU Block Cache`: якщо блоку немає — дискове зчитування та збереження в кеш.
   - Бінарний/лінійний пошук всередині 4 КБ блоку даних.
4. Повернення знайденого значення або помилки `Status::NotFound`.

### 3.3. Модулі ядра та оцінка обсягу коду

| Модуль | Відповідальність та алгоритмічний зміст | Оцінка (рядків коду) |
|---|---|---|
| `memtable/` | Багатозв'язний SkipList, вузли з різними рівнями покажчиків, генерація висоти, безпечні ітератори. | 650 |
| `wal/` | Append-only бінарний запис, обчислення CRC32, розбір сегментів, Crash Replay парсер. | 450 |
| `sstable/` | Генерація незмінних файлів, Delta/Varint енкодинг, бінарний Index Block, парсер SST. | 850 |
| `filter/` | Bloom Filter: подвійне хешування (Murmur3), бітова матриця, конструювання та валідація. | 300 |
| `cache/` | LRU Block Cache: комбінація хеш-таблиці та двобічно зв'язного списку з eviction політикою. | 350 |
| `compaction/` | K-way Merge ітераторів, дворівнева компакція, garbage collection застарілих версій і tombstones. | 700 |
| `db/` | Оркестрація життєвого циклу DBImpl, координування фонових потоків `std::jthread`, публічний API. | 450 |
| **Разом ядро** | **Суто алгоритмічний код (без урахування тестів і бенчмарків)** | **~3 750** |

---

## 4. Специфікація бінарного формату зберігання

### 4.1. Формат запису WAL (Write-Ahead Log Record)

WAL-файл починається з 8-байтового заголовка: magic `"LSML"` (4 байти) і версія формату `uint32` LE (= 1). Далі йдуть записи; кожен запис має наступну байтову структуру (уточнено під час реалізації, див. 9.3):

- **Record CRC32** (4 байти, зміщення 0): IEEE 802.3 контрольна сума байтів [4, 13) запису (тип і довжини), ключа та значення.
- **Record Type** (1 байт, зміщення 4): `0x01` для PUT, `0x02` для DELETE (Tombstone).
- **Key Length** (4 байти, Little-Endian, зміщення 5).
- **Value Length** (4 байти, Little-Endian, зміщення 9; для DELETE дорівнює 0).
- **Header CRC32** (4 байти, зміщення 13): контрольна сума байтів [0, 13). Читач перевіряє її до того, як використати довжини, тож пошкоджена довжина дає `Corruption`, а не хибний «обрізаний кінець».
- **Key Data** (Key Length байтів, ≤ 64 КіБ).
- **Value Data** (Value Length байтів; ключ + значення ≤ 64 МіБ).

Межі розмірів ключа й значення визначено в одному місці (`include/lsm/options.h`), їх перевіряють і письменник, і читач.

### 4.2. Математичні формули підсистем

#### 4.2.1. Масштабування Bloom Filter

Оптимальна кількість хеш-функцій *k* та необхідна кількість бітів на ключ *m/n* для досягнення цільової ймовірності хибнопозитивного спрацьовування *p* ≤ 0.01 (1%):

```
m/n = -ln(p) / (ln(2))² ≈ 9.59 ⇒ 10 bits/key
k   = (m/n) * ln(2) = 10 * 0.69315 ≈ 7 hash functions
```

Для уникнення додаткових обчислень використовується подвійне хешування за формулою Кірша-Мітценмахера:

```
g_i(x) = h_1(x) + i * h_2(x)  (mod m),  i ∈ [0, k-1]
```

де *h₁(x)* та *h₂(x)* — дві 64-бітні половини 128-бітного значення MurmurHash3 (варіант x64_128).

#### 4.2.2. Оцінка висоти SkipList

Імовірність досягнення висоти *h* для вузла при ймовірнісному параметрі *p* = 0.25:

```
P(Height = h) = (1 - p) * p^(h-1)
```

Математичне сподівання кількості порівнянь при пошуку в SkipList з *N* елементами:

```
E[Search Steps] = O(log_(1/p)(N) / p) = O(log N)
```

### 4.3. Формат файлу SSTable (.sst)

Файл складається з послідовності блоків:

1. **Data Block 0 ... N**: Масив відсортованих пар ключ-значення цільового розміру (за замовчуванням 4096 байтів; блок закривається, щойно досягає цілі). Включає масив зміщень (restarts) для швидкого бінарного пошуку з Delta Encoding.
2. **Filter Block**: Серіалізований Bloom Filter для всіх ключів файлу.
3. **Index Block**: Зберігає для кожного Data Block його граничний ключ (найбільший ключ у блоці) та BlockHandle (offset + size).
4. **Footer** (фіксовані 56 байтів у самому кінці файлу, версія формату 2; уточнено під час реалізації, див. 9.3):
   - Filter Block Handle (offset: `uint64`, size: `uint64`; size 0 — фільтра немає).
   - Index Block Handle (offset: `uint64`, size: `uint64`).
   - Версія формату (`uint32` = 2), прапорці (`uint32`, біт 0: фільтр побудовано за user key), ідентифікатор компаратора (`uint32`, CRC32 від `Comparator::Name()`), CRC32 футера (`uint32`, за байтами [0, 44)).
   - Magic Number (8 байтів): константа `0xDB47534D5F4B5631`; на диску це байти `31 56 4B 5F 4D 53 47 DB` (`"1VK_MSG"` і `0xDB`).

Кожен блок (data, filter, index) супроводжується 4-байтовим трейлером із CRC32 його вмісту.

---

## 5. C++ API та інтерфейси

Інтерфейс уточнено під час реалізації (повні коментарі-контракти — у `include/lsm/*.h`):

```cpp
namespace lsm {

enum class StatusCode {
    kOk = 0,
    kNotFound = 1,
    kCorruption = 2,
    kIOError = 3,
    kInvalidArgument = 4,
    kNotSupported = 5   // файл новішої версії формату (не те саме, що пошкоджений)
};

class [[nodiscard]] Status {
public:
    static Status OK();  // а також NotFound(), Corruption(), IOError(), ...
    bool ok() const;
    bool is_not_found() const;
    bool is_corruption() const;
    bool is_io_error() const;
    bool is_invalid_argument() const;
    bool is_not_supported() const;
    std::string to_string() const;
};

struct Options {
    size_t write_buffer_size = 4 * 1024 * 1024;     // 4 MB MemTable
    size_t block_size = 4 * 1024;                   // 4 KB: цільовий розмір Data Block
    size_t block_cache_capacity = 32 * 1024 * 1024; // 32 MB LRU Cache
    int bloom_bits_per_key = 10;                    // ~1% false positive; 0 — без фільтра
    bool sync_wal = false;                          // Synchronous fsync on Put
    // Розширення: block_restart_interval, verify_checksums, comparator, env,
    // create_if_missing, error_if_exists, level0_compaction_trigger,
    // level0_stop_writes_trigger, target_file_size, cache_shard_bits.
    // Усі числові опції перевіряє Open (InvalidArgument), модулі їх не «виправляють».
};

// Помилки «липкі»: після першої помилки status() не OK, Valid() == false.
// key()/value() вимагають Valid().
class Iterator {
public:
    virtual ~Iterator() = default;
    virtual bool Valid() const = 0;
    virtual void SeekToFirst() = 0;
    virtual void Seek(std::string_view target) = 0;
    virtual void Next() = 0;
    virtual std::string_view key() const = 0;
    virtual std::string_view value() const = 0;
    virtual Status status() const = 0;
};

class StorageEngine {
public:
    static Status Open(const std::string& db_path, const Options& options,
                       std::unique_ptr<StorageEngine>* db);
    virtual ~StorageEngine() = default;

    virtual Status Put(std::string_view key, std::string_view value) = 0;
    virtual Status Delete(std::string_view key) = 0;
    // OK і *value, або NotFound (ключа немає чи його видалено).
    virtual Status Get(std::string_view key, std::string* value) = 0;

    // Ключі з [start_key, end_key) (кінець не входить), знімок на момент виклику.
    virtual std::unique_ptr<Iterator> Scan(std::string_view start_key,
                                           std::string_view end_key) = 0;
    virtual std::unique_ptr<Iterator> NewIterator() = 0;  // без меж
    virtual Status Sync() = 0;   // fsync поточного WAL
    virtual Status Close() = 0;  // повертає першу фонову помилку, якщо була

    // Обслуговування та тестові хуки (розширення): FlushMemTable(),
    // CompactAll(), GetStats(), CheckInvariants().
};

} // namespace lsm
```

### 5.2. Поведінка Iterator при паралельних або послідовних модифікаціях (Put/Delete)

- **Семантика знімка (Snapshot-like View):**
  - При виклику `db.Scan(start_key, end_key)` або `db.NewIterator()` створюється ітератор, прив'язаний до фіксованої послідовності версій на момент відкриття.
  - Якщо інші потоки (або той самий) роблять `Put`/`Delete` після створення ітератора: ітератор не гарантує відображення нових змін, зроблених після його створення, але гарантує валідність пам'яті (Memory Safety) — він не падає в UB/Segfault і повертає консистентний зріз даних.
    *(оскільки SSTable файли на диску є Immutable, а вузли у SkipList керуються через atomic-покажчики/shared_ptr або tombstone-маркери, активний ітератор захищений від руйнування внутрішнього стану).*
- **Інвалідація під час Compaction:**
  - Файли SSTable, які читає відкритий ітератор, утримуються через `std::shared_ptr` (або механізм Reference Counting файлових дескрипторів). Навіть якщо фоновий потік компакції злив ці файли й створив нові, старі файли не видаляються фізично з диска доти, доки ітератор не буде знищено (destructor звільняє ref-count).

---

## 6. Стратегія тестування ПЗ

### 6.1. Матриця методів та інструментів тестування

| Рівень | Метод | Інструменти | Мета та об'єкт перевірки |
|---|---|---|---|
| L1 | Unit Testing | Google Test | Ізольована перевірка окремих алгоритмів (SkipList, Bloom Filter, LRU Cache, бінарне кодування). |
| L2 | Property-Based Testing | RapidCheck | Генерація тисяч випадкових операцій та перевірка математичних інваріантів. |
| L3 | Differential Testing | RocksDB C++ / `std::map` | Паралельний прогін довільних послідовностей на нашому рушії та еталонних оракулах. |
| L4 | Fuzzing | LLVM libFuzzer | Подача деформованих/битих бінарних блоків SSTable та WAL для перевірки надійності обробки помилок та відсутності UB/Segfault. |
| L5 | Fault Injection | Mock VFS / Linux syscall interception | Симуляція раптових падінь живлення (Crash Recovery) та відмов диска (ENOSPC, EIO). |
| L6 | Mutation Testing | Mull (LLVM IR) | Вимірювання живучості мутантів (інжекція помилок у бінарний пошук, обчислення CRC, compaction). |
| L7 | Dynamic Analysis & Sanitizers | Valgrind, ASan/UBSan/TSan | Перевірка відсутності витоків пам'яті, UB, гонитв даних (data races) та невалідних доступів до пам'яті під навантаженням. |
| L8 | Benchmarking & Performance | Google Benchmark, perf | Вимірювання Throughput (ops/sec) для читання/запису, латентності операцій (p50, p99) та оцінка деградації при компакції. |

### 6.2. Каталог перевірок та інваріантів (L1–L5)

#### L1: Модульні тести (Google Test)

- **U-01**: SkipList — коректність вставки, пошуку та видалення на випадкових 100 000 ключах; перевірка коректності порядку ітератора.
- **U-02**: Bloom Filter — перевірка 0% False Negatives (якщо ключ додано, фільтр ніколи не повертає false) та емпіричний вимір False Positive Rate (≤ 1.2% при 10 бітах/ключ).
- **U-03**: LRU Block Cache — витіснення найменш використовуваних сторінок при перевищенні ліміту пам'яті; повторний доступ оновлює позицію.
- **U-04**: SSTable Builder & Reader — валідація формату, читання магічного числа, правильність розпакування Delta-кодованих блоків.
- **U-05**: WAL Logger — перевірка коректності обчислення CRC32 та виявлення зміненого байтика у тілі запису.

#### L2: Property-Based тестування (RapidCheck)

- **P-01** (Round-trip інваріант блоку): `decodeBlock(encodeBlock(entries)) == entries` для будь-яких валідних відсортованих наборів ключів і значень.
- **P-02** (Інваріант читання після видалення): Для будь-якої послідовності операцій над ключем *k*: якщо останньою операцією був `Delete(k)`, то `Get(k)` гарантовано повертає `Status::NotFound`.
- **P-03** (Монотонність ітератора): Для довільних збережених даних результат виклику `Scan(start, end)` повертає послідовність *k₁ < k₂ < ... < kₙ*, де кожен ключ строго більший за попередній згідно з лексикографічним порядком.
- **P-04** (Інваріант Compaction): Множина пар ключ-значення, видима через `Scan()` до запуску процедури компакції, строго еквівалентна множині після її завершення.

#### L3: Диференційне тестування

- **D-01**: Створюється тестовий harness, який генерує випадкові ланцюжки з *N* = 50 000 операцій (Put, Get, Delete, Scan). Кожна операція паралельно надсилається до нашого LSM-рушія та до `std::map<std::string, std::string>`. Після кожної операції стан результатів та повернених значень звіряється на 100% відповідність.
- **D-02**: Звірка поведінки range scan з RocksDB при граничних умовах (пустий діапазон, діапазон за межами наявних ключів, ключі однакового префіксу).

#### L4: Фазинг (LLVM libFuzzer)

- **F-01** (SSTable Parser Fuzzing): Генерація спотворених байтових послідовностей у Data Blocks, Index Blocks та Footer. Рушій зобов'язаний повертати `Status::Corruption` і в жодному разі не допускати Heap-buffer-overflow, Segmentation fault або Undefined Behavior.
- **F-02** (WAL Replay Fuzzing): Подача обрізаних та пошкоджених файлів журналів із рандомними бітовими зсувами. Replay повинен відновлювати записи до першого битого сегмента з помилкою CRC і коректно зупинятися без падіння процесу.

#### L5: Fault Injection та Crash Consistency

- **FI-01** (Torn Write Replay): Симуляція аварійного завершення процесу посеред запису блоку WAL (запис половини байтів). Перевірка, що після виклику `Open()` відновлюються всі транзакції до моменту обриву.
- **FI-02** (Disk Full Handling): Симуляція повернення системою помилки `ENOSPC` під час скидання Immutable MemTable на диск. Рушій не повинен втрачати дані з пам'яті й зобов'язаний повернути зрозумілий статус помилки користувачу.

#### L6: Мутаційне тестування (Mull)

- **M-01** (SkipList Boundaries): Інжекція мутацій в оператори порівняння (`<` на `<=`, пропуск оновлення рівнів `forward[i]`). Тести U-01 та P-03 зобов'язані впасти.
- **M-02** (Bloom Filter Logic): Зміна коефіцієнтів у формулі подвійного хешування Кірша-Мітценмахера або масок бітового масиву. Тест U-02 зобов'язаний зафіксувати сплеск False Negatives.
- **M-03** (Binary Search in SST): Мутація умов виходу (`low <= high`) та розрахунку середини блоку `mid`. Тести P-01 та U-04 зобов'язані провалитися.
- **M-04** (Tombstone Pruning): Видалення умови перевірки маркера видалення під час K-way merge. Тести P-02 та P-04 зобов'язані зафіксувати повернення видаленого ключа.

#### L7: Динамічний аналіз та Concurrency (ASan, TSan, UBSan)

- **S-01** (Memory Sanitization): Прогін усього набору тестів під AddressSanitizer та LeakSanitizer — відсутність use-after-free, heap-buffer-overflow та витоків пам'яті.
- **S-02** (Data Race Detection): Запуск 16 паралельних потоків (суміш Put, Get, Delete та активних ітераторів Scan) під ThreadSanitizer — 0 гонитв даних при доступі до MemTable та файлових дескрипторів.
- **S-03** (Undefined Behavior): Виконання операцій бінарної серіалізації чисел Little-Endian та розрахунку CRC32 під UBSan — відсутність знакових переповнень і невалідних бітових зсувів.

#### L8: Продуктивність та регресія (Google Benchmark)

- **B-01** (Sequential Write Throughput): Вимірювання пропускної спроможності запису батчами (цільовий throughput: ≥ 150 000 ops/sec).
- **B-02** (Random Read Latency): Оцінка затримок випадкового читання з холодного та гарячого кешу (вимірювання метрик p50, p99).
- **B-03** (Compaction Overhead): Оцінка впливу фонового K-way merge на деградацію затримок читання.

---

## 7. Гейти якості (Quality Gates & CI/CD)

- **G-01 (Coverage Gate)**: Branch Coverage ядра ≥ 90%, Line Coverage ≥ 92% (вимірюється через llvm-cov / lcov).
- **G-02 (Mutation Score Gate)**: Загальний показник стійкості до мутацій у Mull ≥ 80% (для компонентів `sstable/`, `memtable/`, `wal/` ≥ 85%). Кожен мутант, що вижив, повинен бути або вбитий новим тестом, або документований як еквівалентний.
- **G-03 (Sanitizers Clean)**: 100% тестів проходять перевірку Valgrind, AddressSanitizer (ASan), UndefinedBehaviorSanitizer (UBSan) та ThreadSanitizer (TSan) без жодного попередження.
- **G-04 (Non-crashing Fuzzing)**: Щонайменше 1 година безперервного фазингу libFuzzer на корпусі пошкоджених файлів без падінь.

---

## 8. Графік реалізації (Milestones)

```
M0: Каркас проєкту & CI
 └──> M1: MemTable & WAL (RapidCheck)
       └──> M2: SSTable, Bloom Filter & LRU
             └──> M3: Compaction & API (Differential)
                   └──> M4: Fuzzing & Core Size Verification
                         └──> M5: Mutation Testing & Final Release
```

- **M0**: Каркас проєкту CMake/CTest, інтеграція Google Test, Clang Sanitizers та CI на GitHub Actions.
- **M1**: Реалізація `MemTable` (SkipList) та бінарного `WAL` з тестами інваріантів RapidCheck (P-01, P-02).
- **M2**: Реалізація `SSTable Builder`, `Block Parser`, `Bloom Filter`, `LRU Cache`.
- **M3**: Реалізація `Compaction Engine` (K-way merge), публічний API `Scan`/`Put`/`Get`/`Delete`, диференційні тести проти `std::map`, багатопотокові стрес-тести під TSan.
- **M4**: Інтеграція фазингу libFuzzer та підрахунок чистого коду ядра (гейт ≥ 3 500 рядків).
- **M5**: Прогін мутаційного тестування Mull, дотискання тестів до Mutation Score ≥ 80%, фінальний звіт і підготовка до захисту.

---

## 9. Стан реалізації (Implementation Status)

> Розділ додано під час реалізації. Де розділи 1–8 залишали деталь відкритою або суперечили самі собі, рішення записано тут (9.2, 9.3), а відповідні місця розділів 1–8 виправлено з посиланням сюди. Решта розділів 1–8 — початковий план; відхилення від нього перелічено в 9.7.

### 9.1. Етапи M0–M5

| Етап | Що реалізовано | Код | Стан |
|---|---|---|---|
| M0 | CMake/CTest, Google Test, RapidCheck, опція `LSM_SANITIZE` (ASan/UBSan/TSan), CI на GitHub Actions | `CMakeLists.txt`, `tests/CMakeLists.txt`, `.github/workflows/ci.yml` | виконано |
| M1 | Arena, конкурентний SkipList (*p* = 1/4, MaxLevel = 16, двонаправлений ітератор), MemTable з tombstone-ами та політикою flush, WAL writer/reader | `src/util/`, `src/memtable/`, `src/wal/` | виконано |
| M2 | Delta/Varint блоки з restart points, SSTable builder/reader, Bloom filter (Murmur3 + Kirsch-Mitzenmacher), шардований LRU block cache, flush MemTable → L0 SSTable, абстракція файлової системи `Env` (реальна ФС + in-memory) | `src/sstable/`, `src/filter/`, `src/cache/`, `src/db/builder.*`, `include/lsm/env.h`, `src/env/` | виконано |
| M3 | MANIFEST і CURRENT (`VersionEdit`, `VersionSet`), K-way merge (`MergingIterator` на `std::priority_queue`), `CompactionIterator`, компакція L0 → L1 з розбиттям виходу за `target_file_size`; `StorageEngine` (`DBImpl`): окремий WAL на кожну MemTable, один фоновий потік для flush і компакції, відновлення, ітератор зі знімком і межами діапазону, видалення застарілих файлів, блокування каталогу | `src/db/version_*`, `src/compaction/`, `src/db/db_impl.*`, `src/db/db_iter.*`, `include/lsm/db.h` | виконано |
| M4 | 5 цілей libFuzzer з оракулами статусу (`wal_reader`, `block`, `table`, `version_edit`, `recovery`), автономний драйвер мутацій для запуску тих самих цілей у ctest; підрахунок коду ядра | `fuzz/` | виконано |
| M5 | Гейт покриття G-01 (llvm-cov) у CI; Mull: конфігурація та CI jobs, по одній на модуль (не блокують збірку, див. 9.5); бенчмарки B-01…B-03; інструменти для реального середовища: `lsm_cli` (ручна робота з базою), `lsm_crashtest` (реальне знищення процесу-письменника і перевірка відновлення), `lsm_soak` (тривале навантаження на диску з оракулом `std::map`) | `scripts/coverage.sh`, `mull.yml`, `bench/`, `tools/`, `.github/workflows/ci.yml` | виконано |

**Обсяг коду.** Ядро (`src/` і `include/`, 63 файли): 5 796 рядків коду без порожніх рядків і рядків-коментарів (7 544 рядки усього) — гейт M4 (≥ 3 500) виконано. Для порівняння: тести — 7 873, фазинг — 552, бенчмарки — 190, інструменти — 1 077 рядків коду.

| Модуль | Рядків коду |
|---|---|
| `src/db/` | 1 923 |
| `src/sstable/` | 1 040 |
| `src/env/` | 655 |
| `src/util/` | 529 |
| `src/wal/` | 365 |
| `src/memtable/` | 401 |
| `src/compaction/` | 305 |
| `src/cache/` | 226 |
| `src/filter/` | 137 |
| `include/lsm/` | 215 |

**Тести.** ctest запускає 474 тести: 450 тестів Google Test (`lsm_tests`), 17 властивостей RapidCheck (`lsm_property_tests`), 5 прогонів цілей фазингу з автономним драйвером (`fuzz_<ціль>_smoke`, від 1 500 до 20 000 мутацій кожен) і 2 короткі прогони інструментів на реальній файловій системі (`tools_crash_loop_smoke`: 8 знищень процесу; `tools_soak_smoke`: 20 000 операцій). Невдалу властивість RapidCheck можна відтворити: `RC_PARAMS="seed=<seed з виводу>" build/tests/lsm_property_tests`.

### 9.2. Рішення, зафіксовані під час реалізації

Кожне рішення перевіряє названий тест.

1. **Сумісність формату.** Формат лише в стилі LevelDB і не читається LevelDB/RocksDB: контрольна сума — CRC-32 IEEE 802.3 (не CRC-32C з маскуванням), трейлер блоку без байта стиснення, футер з версією, прапорцями та ідентифікатором компаратора. Що правильно, вирішує розділ 4, а не код: `TableTest.MagicNumberKnownAnswer`, `FooterFieldsKnownAnswer`, `FirstDataBlockKnownAnswer`, `BlockTest.LayoutKnownAnswer`, `WalTest.RecordLayoutKnownAnswer`, `FileHeaderKnownAnswer`, `VersionEditTest.KnownAnswerForCounters` — очікувані байти виписано вручну з розділів 4.1, 4.3 і 9.3.
2. **Версії форматів.** WAL має заголовок файлу з версією, таблиця — версію у футері. Файл новішої версії дає `Status::NotSupported`, а не `Corruption`, тож відновлення відрізняє новий файл від пошкодженого (`WalTest.NewerFormatVersionIsNotSupported`, `TableTest.OtherFormatVersionIsNotSupported`, `UnknownFlagIsNotSupported`).
3. **Файл записує, як його створено.** Футер таблиці містить прапорець «фільтр за user key» та ідентифікатор компаратора; MANIFEST — ім'я компаратора. Відкриття іншим компаратором чи в іншому режимі фільтра дає `InvalidArgument` (`TableTest.OtherComparatorIsInvalidArgument`, `OtherFilterModeIsInvalidArgument`, `VersionSetTest.OtherComparatorIsInvalidArgument`, `EngineTest.OtherComparatorIsRejectedAtOpen`).
4. **Номери послідовності не зберігаються у WAL.** Рушій ніколи не дописує в наявний журнал: кожна MemTable і кожен `Open` починають новий WAL-файл. Запис MANIFEST після flush одночасно фіксує нову таблицю, номер першого живого WAL (`log_number`) і `last_sequence`. Replay призначає номери від `last_sequence + 1` у порядку файлів і записів, тож вони не перетинаються з номерами в таблицях, а вже скинутий у таблицю журнал не відтворюється повторно (`EngineTest.SequenceNumbersContinueAcrossReopen`, `ReopenReplaysTheWal`, `RecoveryFlushesALargeLogIntoSeveralTables`). Останній запис отримує номер 2⁵⁶ − 1; наступний `Put` дає `InvalidArgument`, а WAL, у якому записів більше, ніж лишилося номерів, — `Corruption` під час `Open` (`SequenceNumbersEndAtTheMaximum`, `ReplayPastTheLastSequenceNumberIsCorruption`).
5. **Відновлення після `Corruption` у WAL.** Пошкоджений запис усередині журналу (помилка CRC, невідомий тип, DELETE зі значенням, довжина понад межі) — `Open` повертає `Corruption` з іменем файлу і не змінює жодного файлу; рішення лишається за користувачем (`EngineTest.DamagedWalRecordFailsOpenAndChangesNothing`, ціль фазингу `recovery`). Запис, обрізаний кінцем файлу, і кінець журналу з самих нульових байтів (будь-якої довжини) — це обірваний запис (torn tail): попередні записи застосовано, `Open` успішний, нові записи йдуть у новий WAL. Нулі, за якими йдуть ненульові байти, — `Corruption` (`WalTest.ZeroFilledTailIsTornTail`, `ZerosFollowedByDataAreCorruption`, `EngineTest.TornWalTailIsRecoveredAndLaterWritesSurvive`).
6. **Межі розмірів.** Ключ ≤ 64 КіБ, значення ≤ 64 МіБ − 64 КіБ; межі визначено один раз (`include/lsm/options.h`) і їх однаково перевіряють `Put`, WAL writer і reader, MemTable і TableBuilder; запис рівно на межі приймається (`WalTest.RecordAtTheLimitsIsWrittenAndRead`, `ReaderReturnsEveryRecordTheWriterAccepted`, `EngineTest.SizeLimitsAreInvalidArgumentAndNotSticky`, `ValueOfTheMaximumSizeIsAccepted`, `MemTableTest.ValueAtLimitIsAccepted`, `TableTest.EntryAtTheSizeLimitsIsAccepted`).
7. **Розмір блоку — цільовий,** не фіксований (2.1, 4.3).
8. **Сигнатура `Get`:** `Status Get(std::string_view key, std::string* value)`, `NotFound` для відсутнього або видаленого ключа (2.1, 5).
9. **Точкові пошуки всередині рушія** повертають `LookupResult` {`kFound`, `kDeleted`, `kNotPresent`}: «видалено — зупинись» і «немає тут — шукай далі» більше не кодуються одним `NotFound`. `Status` — лише для помилок (`MemTableTest.TombstoneAnswersDeletedNotNotPresent`, `BuilderTest.LookupInFlushedTableFindsTombstone`, `TableProperty.PP1_LookupAtEverySnapshotMatchesVersionModel`).
10. **Кеш і запис, більший за шард.** Такий запис не кешується, наявне відображення того самого ключа видаляється, решта записів лишається; сумарне використання ніколи не перевищує ємності (`LRUCacheTest.OversizedEntryIsRejectedAndOthersStay`, `OversizedReplacementRemovesOldMapping`, `UsageNeverExceedsCapacityAfterAnyInsert`, `LRUCacheProperty.BoundedUsageAndRecentEntryPresent`). Кожна таблиця має власний вигляд кешу з приватним ідентифікатором (`TableProperty.PP2_TwoTablesOnOneCacheReturnTheirOwnData`).
11. **WAL writer після відмови.** Відмова в неприпустимому записі (`InvalidArgument`) нічого не пише й не є липкою; помилка запису чи `fsync` — липка (`WalTest.RefusedRecordIsNotSticky`, `DiskFullErrorIsSticky`, `FailedSyncOfSyncedWriterIsSticky`).
12. **Хто заморожує MemTable:** письменник, під м'ютексом запису (2.3).
13. **Контракт ітератора.** Помилки липкі; `key()`/`value()` вимагають `Valid()` (`CraftedBlockTest.ErrorsAreSticky`, `TableTest.IteratorErrorIsStickyAcrossSeeks`, `MergingIteratorTest.ChildErrorStopsTheMergeAndIsSticky`).
14. **`Scan` і знімки.** `Scan(start, end)` повертає `[start, end)`, порожній діапазон, якщо `end <= start`; `Seek` не виходить за межі. `NewIterator()` — без меж. Ітератор читає знімок на момент створення і тримає свої MemTable та таблиці через `shared_ptr`; файл таблиці, яку злила компакція, видаляється лише після того, як його відпустить останній читач (`EngineScanTest.*`).
15. **Фонова помилка липка.** Після невдалого flush, компакції, запису у WAL чи `Sync` кожен запис повертає ту саму помилку, бо рушій не знає, що з журналу довговічне. Читання тривають, `Close` повертає помилку, а наступний `Open` відновлює все, що є у WAL (`EngineFaultTest.FailedFlushStopsWritesAndReopenRecoversThem`, `FailedSyncIsStickyAndReopenRecovers`). `Close` синхронізує WAL і повертає помилку цього `fsync`; після `Close` кожен виклик дає `InvalidArgument`, також після фонової помилки (`EngineTest.CloseReportsAFailedWalSync`, `CallsAfterCloseAreInvalidArgumentAfterAnErrorToo`).
16. **Пошкоджена таблиця.** `Get` і скани, яким потрібен пошкоджений блок, повертають `Corruption`; інші читання й записи тривають. Компакція, що читає пошкоджену таблицю, стає фоновою помилкою (`EngineTest.DamagedTableFailsOnlyTheReadsThatNeedIt`, `CompactionTest.InputCorruptionFailsTheCompaction`).
17. **Контракт `Env` і модель збоїв.** Контракт записано в `include/lsm/env.h` (коди помилок для відсутніх файлів, перейменування, довговічність); обидві реалізації проходять один параметризований тест (`BothEnvs/EnvContractTest.*`, 58 випадків) і властивість `EnvProperty.MemEnvBehavesLikeTheFileSystem`. Відключення живлення моделює `PowerCutEnv`: після збою лишається вміст кожного файлу на момент його останнього `Sync` і записи каталогу на момент останнього `SyncDir`. Гарантії:
    - з `sync_wal = true` кожен підтверджений запис переживає відключення живлення;
    - з `sync_wal = false` після успішного `Sync()` переживають усі попередні записи, також записи попередніх MemTable;
    - після збою процесу (ОС зберігає записане) переживає кожен підтверджений запис;
    - нові таблиці, MANIFEST і CURRENT публікуються атомарно й довговічно: запис у `NNNNNN.tmp` → `Sync` → перевірка повторним відкриттям → `rename` → `SyncDir`.

    Перевірка: `EngineCrashTest.EveryCrashPointKeepsTheAcknowledgedWrites` (відключення живлення перед кожною з 1 458 змінювальних операцій ФС навантаження з flush, компакціями, зміною WAL і MANIFEST; відновлений стан — рівно підтверджені записи, плюс щонайбільше запис, що виконувався в момент збою), `EveryCrashPointKeepsTheWritesBeforeSync`, `EngineDurabilityTest.SyncCoversWritesOfEarlierMemTables`, `BuilderTest.FlushedTableSurvivesPowerCut`, `WriteFileAtomicallyTest.*`.
18. **Компакція.** Два рівні: L0 (результати flush, діапазони можуть перетинатися) і L1 (відсортований, без перетинів). Компакція бере всі файли L0 (коли їх ≥ `level0_compaction_trigger` або за `CompactAll`) і всі файли L1, що з ними перетинаються, залишає найновішу версію кожного ключа і видаляє tombstone-и: L1 — останній рівень, а всі старіші версії ключа є серед вхідних файлів. Flush tombstone-и зберігає. Компакція починається, щойно в L0 стає `level0_compaction_trigger` файлів; коли їх `level0_stop_writes_trigger`, запис, якому потрібна нова MemTable, чекає на компакцію (`CompactionTest.*`, `CompactionIteratorTest.*`, `EngineTest.TombstoneIsDroppedOnlyAtTheLastLevel`, `WritesWaitWhileLevel0IsFull`, `CompactionStartsWhenLevel0ReachesTheTrigger`, `WritesWaitWhileLevel0IsAtTheStopTrigger` — тут компакцію тримає хук читання `FaultInjectionEnv`, тож очікування гарантоване, а не залежить від таймінгу). Невдача будь-якого виклику ФС під час компакції не змінює ні файлів, ні списку файлів (`CompactionTest.EveryFailedCallLeavesNoOutput`, `VersionSetTest.EveryFailedCallOfLogAndApplyIsRecoverable`).
19. **Опції** перевіряються один раз у `Open` (`InvalidArgument`); `env == nullptr` означає `Env::Default()`; модулі нічого не «виправляють» (`EngineTest.OptionsOutOfRangeAreInvalidArgument`, `BloomFilterTest.PolicyNeedsAtLeastOneBitPerKey`).
20. **Каталог бази.** Файл `LOCK`: другий `Open` того самого каталогу дає `IOError` (`EngineTest.SecondOpenFailsWhileTheDatabaseIsLocked`). Під час `Open` видаляються залишки збою (таблиці, яких не називає MANIFEST, файли `.tmp`), а номери знайдених файлів ніколи не використовуються повторно (`LeftoversOfACrashAreRemovedAtOpen`, `VersionSetTest.RecoveryContinuesAtTheNextFileNumber`, `NumbersOfAppliedFilesAreNotReused`). Якщо `Open` не зміг оновити MANIFEST, створений ним WAL видаляється (`EngineTest.FailedManifestUpdateAtOpenRemovesTheNewWal`). Файли з чужими іменами не видаляються (`FilesOfOtherProgramsAreKept`).

### 9.3. Бінарні формати

Формати WAL (4.1) і SSTable (4.3) наведено вище; далі — деталі, яких там немає.

- **Внутрішній ключ.** MemTable і SSTable зберігають `user_key | fixed64(seq << 8 | type)`, де `type` збігається з байтом типу WAL (`0x01` PUT, `0x02` DELETE). Порядок: user key за зростанням, потім sequence за спаданням — найновіша версія першою. Номери послідовності — від 1 до 2⁵⁶ − 1. Bloom filter будується за user key.
- **Data Block.** Запис: `varint32 shared | varint32 non_shared | varint32 value_len | key_delta | value`; restart interval за замовчуванням 16 (`Options::block_restart_interval`); блок закінчується масивом `fixed32` restart-зміщень і їх кількістю. Читач перевіряє, що перше зміщення — 0, зміщення строго зростають і кожне вказує на початок запису з `shared == 0`.
- **Index Block.** Ключ запису — найбільший ключ data-блоку; значення — `varint64 offset | varint64 size`. Restart interval індексу = 1.
- **Bloom filter.** Бітовий масив (мінімум 64 біти) + 1 байт *k*; *k* = round(bits_per_key · ln 2), обмежено [1, 30]. Невідоме *k* трактується як «можливо присутній».
- **MANIFEST і CURRENT.** MANIFEST має формат WAL (4.1); кожен запис — PUT з порожнім ключем, значення якого — закодований `VersionEdit`: послідовність полів «тег `varint32` + значення» (1 — ім'я компаратора, 2 — `log_number`, 3 — наступний номер файлу, 4 — `last_sequence`, 5 — видалений файл: рівень і номер, 6 — новий файл: рівень, номер, розмір, кількість записів, найменший і найбільший ключ). Невідомий тег, обрізане поле чи рівень поза [0, 2) — `Corruption`. Кожен `Open` пише новий MANIFEST зі знімком стану; `CURRENT` містить `MANIFEST-NNNNNN\n` і замінюється атомарно.
- **Імена файлів:** `NNNNNN.log` (WAL), `NNNNNN.sst` (таблиця), `NNNNNN.tmp` (файл до публікації), `MANIFEST-NNNNNN`, `CURRENT`, `LOCK`.

### 9.4. Відповідність тестів каталогу 6.2

| ID | Тест(и) | Що перевірено менше, ніж у каталозі |
|---|---|---|
| U-01 | `SkipListTest.InsertAndLookup100kRandomKeys`, `SeekFindsFirstGreaterOrEqual`, `BackwardIteration`, `HeightDistributionIsGeometric`, `MaxHeightGrowsLogarithmically` | SkipList не має операції видалення (видалення — це tombstone у MemTable, `MemTableTest.*`) |
| U-02 | `BloomFilterTest.NoFalseNegativesAndLowFalsePositiveRate` (≤ 1.2 % для 1 000…100 000 ключів), `FilterBitsKnownAnswer`, `ParametersFollowTheFormulas`, `BloomProperty.NoFalseNegatives`, `FilterBlockBuilderTest.*` | — |
| U-03 | `LRUCacheTest.EvictsLeastRecentlyUsed`, `LookupRefreshesRecency`, `EvictionIsByCharge`, `UsageNeverExceedsCapacityAfterAnyInsert`, `LRUCacheProperty.BoundedUsageAndRecentEntryPresent` | — |
| U-04 | `TableTest.MagicNumberKnownAnswer`, `FooterFieldsKnownAnswer`, `FirstDataBlockKnownAnswer`, `BlockTest.LayoutKnownAnswer`, `RestartEntryStoresFullKeyKnownAnswer`, `TableTest.RoundTripAcrossManyBlocks`, `TableProperty.BuildReadRoundTrip` | — |
| U-05 | `WalTest.RecordLayoutKnownAnswer`, `ChangedByteAnywhereInMiddleRecordIsCorruption`, `DamagedLengthBeforeIntactRecordIsCorruption`, `WalFieldTest.*` (пошкоджене поле з перерахованими CRC), `Crc32Test.*` | — |
| P-01 | `BlockProperty.P01_EncodeDecodeRoundTrip`, `P01_ArbitraryKeysRoundTrip`, `TableProperty.PP3_RestartIntervalOnRawBlocks` | — |
| P-02 | `MemTableProperty.P02_ReadAfterDelete`; на рівні рушія — D-01 | — |
| P-03 | `IteratorProperty.P03_StrictlyIncreasingKeys`, `EngineScanTest.*` | — |
| P-04 | `EngineProperty.P04_ScanIsTheSameAfterCompaction`, `CompactionTest.MergesLevelsKeepingTheNewestValues` | — |
| PP1–PP3 (з рев'ю) | `TableProperty.PP1_LookupAtEverySnapshotMatchesVersionModel`, `PP2_TwoTablesOnOneCacheReturnTheirOwnData`, `PP3_RestartIntervalOnRawBlocks`; генератори дають довгі записи, спільні префікси та ключі-суфікси | — |
| D-01 | `EngineTest.D01_MatchesStdMapAfterEveryOperation`: 50 000 операцій (Put, Delete, Get, Scan), звірка з `std::map` після кожної операції, з flush, компакціями й перевідкриттями посередині; `MemTableTest.RandomOperationsMatchVersionModelAfterEveryOp`; на реальному диску й довільно довго — `tools/lsm_soak` (`tools_soak_smoke`) | — |
| D-02 | `EngineScanTest.ScanReturnsTheHalfOpenRange`, `SeekStaysInsideTheRange` (порожній діапазон, діапазон поза ключами, спільні префікси) | оракул — модель `std::map`, не RocksDB (9.7) |
| F-01 | цілі фазингу `block` і `table` (libFuzzer і `fuzz_*_smoke` у ctest); `TableTest.RandomDamageIsCorruptionOrExactPrefix`, `BlockTest.RandomDamageNeverCrashesAndOnlyReportsCorruption`, `CraftedBlockTest.*`, `BlockCreateTest.*`, `TableTest.*IsCorruption` | — |
| F-02 | цілі фазингу `wal_reader` і `recovery`; `WalRandomDamageTest.*`, `WalProperty.ChangedByteGivesPrefixAndCorruption`, `CutGivesCompletePrefix` | — |
| (MANIFEST) | ціль фазингу `version_edit`; `VersionEditTest.EveryPrefixIsCorruptionOrAShorterEdit`, `VersionSetTest.EveryChangedByteOfTheManifestIsDetected` | (поза каталогом) |
| FI-01 | `WalTest.CutInsideLastRecordIsTornTail`, `WalProperty.CutGivesCompletePrefix`, `EngineTest.TornWalTailIsRecoveredAndLaterWritesSurvive`, `EngineCrashTest.*` (відключення живлення в кожній точці); на реальній ФС — `tools/lsm_crashtest`: процес-письменник знищується (`TerminateProcess`/`SIGKILL`) у випадковий момент, після чого перевіряються всі підтверджені записи (`tools_crash_loop_smoke`) | — |
| FI-02 | `BuilderTest.DiskFullReportsErrorAndKeepsData`, `EveryFailedCallLeavesNoFileAndRetrySucceeds`, `EngineFaultTest.*` (збій кожного виклику ФС будь-якого типу під час роботи й під час відновлення), `CompactionTest.EveryFailedCallLeavesNoOutput` | — |
| M-01…M-04 | Mull у CI (jobs `mutation-<модуль>`), результати в 9.5, розбір мутантів, що вижили, — у 9.9 | — |
| S-01, S-03 | увесь набір під `-DLSM_SANITIZE=address,undefined` | Valgrind не запускався (9.7) |
| S-02 | `EngineConcurrencyTest.S02_SixteenThreadsMixed` під TSan: 16 потоків (6 письменників Put/Delete, 7 читачів Get, 2 потоки Scan, 1 потік flush і компакцій) зі стартовим бар'єром; також `SkipListTest.ConcurrentReadersWithSingleWriter`, `LRUCacheTest.ShardedCacheUnderConcurrentAccess`, `TableTest.ConcurrentReadersWithSmallCacheSeeCorrectValues` | — |
| B-01…B-03 | `bench/lsm_bench` (9.6) | власна програма замість Google Benchmark (9.7) |

### 9.5. Гейти якості: результати

| Гейт | Вимога | Результат | Як виміряно |
|---|---|---|---|
| G-01 | гілки ≥ 90 %, рядки ≥ 92 % | **95.6 % гілок** (1 401 з 1 466), **95.9 % рядків** (3 997 з 4 167) ядра (`src/`) | clang 14, source-based coverage, `llvm-cov`; усі програми, які запускає ctest; `scripts/coverage.sh` (CI job `coverage` падає нижче гейта) |
| G-02 | Mull ≥ 80 % (`sstable/`, `memtable/`, `wal/` ≥ 85 %); кожен мутант, що вижив, вбито або описано | **91.8 %** (1 213 з 1 322 мутантів); `sstable/` 93.4 %, `memtable/` 90.0 %, `wal/` 98.8 %; також `compaction/` 86.0 % (метадані документа вимагають ≥ 85 % і для нього) — **виконано**: кожен із 109 мутантів, що вижили, розібрано в 9.9; не еквівалентні з них лише 2, яких не вбити без збою пристрою | CI jobs `mutation-<модуль>` (Mull 0.34.2, clang 15, Ubuntu 22.04): мутанти лише з модуля, для кожного — юніт-тести модуля; збірку не блокують. Локально Mull не запускався; кожного мутанта, що вижив, перевірено вручну (9.9) |
| G-03 | 0 попереджень ASan, UBSan, TSan, Valgrind | ASan+UBSan: 474 з 474; TSan: 474 з 474 | clang 14, Ubuntu 22.04 (WSL), `setarch -R`; ті самі jobs у CI. Valgrind не запускався |
| G-04 | ≥ 1 год libFuzzer без падінь | 0 падінь і 0 порушень оракулів за 5 × 12 хв | libFuzzer (clang 14), ASan+UBSan, від корпусу зерен кожної цілі; виконань: `table` 57.7 млн, `block` 29.3 млн, `version_edit` 28.6 млн, `wal_reader` 16.7 млн, `recovery` 1.7 млн |
| M4 | ядро ≥ 3 500 рядків | 5 796 | 9.1 |

Примітка до G-01. `gcov`/`lcov` (GCC 11) на наборі тестів до розбору мутантів (9.9) показував 96.9 % рядків і лише 67.8 % гілок: GCC рахує гілки вбудованого коду стандартної бібліотеки та шляхи винятків, яких у вихідному коді немає. Гейт, як і передбачає розділ 7, рахує `llvm-cov` за гілками вихідного коду.

Примітка до G-02. Mull запускає тестову програму один раз на кожного мутанта, тож кожен модуль перевіряє окремий job лише юніт-тестами цього модуля (без повільних циклів `EngineCrashTest`, `EngineFaultTest`, D-01 і `EngineStdEnvTest`); мутант, якого вбиває лише тест іншого модуля, тут лічиться як живий. Мутант із тайм-аутом лічиться вбитим, як і у звіті Mull; тайм-аут не завжди означає, що мутанта виявлено (три такі мутанти першого прогону в повторному вижили, 9.9). Тому тайм-аути останнього прогону звірено з попереднім: кожен із 36 був там тайм-аутом або вбитим, крім `db_impl.cc` 239:12, який вбиває новий тест (9.9).

| Модуль | Мутантів | Вбито | Вижило | Mutation score | До розбору |
|---|---|---|---|---|---|
| `src/db/` | 351 | 307 | 44 | 87.5 % | 79.8 % (71 вижило) |
| `src/sstable/` | 319 | 298 | 21 | 93.4 % | 84.3 % (50) |
| `src/util/` | 170 | 168 | 2 | 98.8 % | 89.4 % (18) |
| `src/env/` | 139 | 121 | 18 | 87.1 % | 70.4 % (40) |
| `src/memtable/` | 100 | 90 | 10 | 90.0 % | 84.2 % (16) |
| `src/wal/` | 80 | 79 | 1 | 98.8 % | 96.2 % (3) |
| `src/filter/` | 71 | 69 | 2 | 97.2 % | 94.4 % (4) |
| `src/compaction/` | 57 | 49 | 8 | 86.0 % | 80.7 % (11) |
| `src/cache/` | 35 | 32 | 3 | 91.4 % | 91.4 % (3) |
| **Разом** | **1 322** | **1 213** | **109** | **91.8 %** | **83.6 %** (216 вижило з 1 320) |

Кількість мутантів у `db/`, `env/` і `memtable/` змінилася разом із кодом (9.8, 9.9). Інструментовано всі програми, а не лише бібліотеку: inline-функції та шаблони із заголовків ядра компілюються і в тестові програми, а лінкер лишає одну копію, тож інакше тести могли виконувати немутовану копію (так було в першому вимірюванні: `memtable/` 57.7 %, `util/` 76.5 %). Розбір кожного мутанта, що вижив, — у 9.9.

Рецензент запускав Mull 0.39.1 на коміті проміжного етапу (до M3): 78.8 % (286 з 363 мутантів), на всьому наборі тестів; з того часу код і тести суттєво змінилися.

### 9.6. Бенчмарки B-01…B-03

`build/bench/lsm_bench` з параметрами за замовчуванням: 200 000 ключів по 15 байтів, значення по 100 байтів, 100 000 випадкових `Get`; опції рушія за замовчуванням (MemTable 4 МБ, блок 4 КБ, кеш 32 МБ, 10 бітів фільтра на ключ, без `fsync` на кожен запис). Збірка Release, MinGW GCC 16, Windows 11, AMD Ryzen 5 6600H, SSD; два прогони на диску дали близькі числа, у таблиці — один із них. «Холодний» кеш — щойно відкритий рушій з порожнім кешем блоків; кеш сторінок ОС не скидається.

| ID | Вимірювання | На диску (NTFS) | У пам'яті (`--mem`) |
|---|---|---|---|
| B-01 | послідовні `Put` | **252 915 оп/с** (29.1 МБ/с) | 1 085 643 оп/с (124.8 МБ/с) |
| B-02 | `Get`, холодний кеш: p50 / p99 / p99.9 | 1.4 / 10.8 / 39.8 мкс | 1.3 / 4.8 / 27.3 мкс |
| B-02 | `Get`, гарячий кеш: p50 / p99 / p99.9 | 1.3 / 2.3 / 4.5 мкс | 1.3 / 2.2 / 4.6 мкс |
| B-03 | `Get` без фонової роботи: p50 / p99 / p99.9 | 1.7 / 3.3 / 5.9 мкс | 1.8 / 3.6 / 6.8 мкс |
| B-03 | `Get` під час компакції: p50 / p99 / p99.9 | 1.8 / 3.8 / 11.2 мкс | 2.0 / 4.0 / 7.2 мкс |
| B-03 | тривалість компакції (L0 з 4 файлів + увесь L1) | 0.36 с | 0.11 с |

B-01 перевищує ціль ≥ 150 000 оп/с. У B-03 обидва вимірювання починаються з однаково прогрітого кешу; під час компакції p99 зростає приблизно на 15 %, p99.9 — приблизно вдвічі (читання конкурують із компакцією за диск і процесор і зустрічають ще не кешовані блоки нових таблиць). Бенчмарк запускається також у CI (job `linux-gcc-release`), але числа віртуальних машин GitHub між собою не порівнювані, тому регресії він не відстежує.

### 9.7. Відхилення від плану

- **D-02 без RocksDB.** RocksDB не підключено як залежність; граничні випадки сканів перевіряються проти моделі `std::map` (9.4).
- **L8: власна програма замість Google Benchmark.** Для p50/p99 потрібні затримки окремих операцій, тому `bench/lsm_bench` міряє кожну операцію сам. B-01 пише окремими `Put`: пакетів записів (write batch) в API немає.
- **L5: без перехоплення системних викликів Linux.** Збої моделюються на рівні `Env`: `FaultInjectionEnv` (збій N-го виклику будь-якого типу, часткові записи, повний диск) і `PowerCutEnv` (лишаються лише синхронізовані дані). Реальне аварійне завершення процесу перевіряє `tools/lsm_crashtest`; реальне відключення живлення — лише вручну, у віртуальній машині (README, «Testing in a real environment»).
- **Valgrind (G-03) не запускався;** ті самі класи помилок покривають ASan і LeakSanitizer.
- **Mull (G-02)** працює лише в CI на Linux, і кожен модуль перевіряють лише його юніт-тести (9.5). Мутанти, що відрізняються тільки на Windows, і два, яких не вбити без збою пристрою, описано в 9.9.
- **Один фоновий потік** замість двох (2.3), **два рівні** (L0, L1) замість Size-Tiered/Leveled з багатьма рівнями.

### 9.8. Дефекти, знайдені під час M3–M5

Окрім трьох дефектів із рецензії проміжного етапу (заголовок WAL з CRC, спільні межі розмірів, ємність шардованого кешу), виправлено:

1. **Restart-зміщення всередині останнього запису блоку** приймалося; `Seek` через нього декодував запис із середини. Знайшла ціль фазингу `block`; тепер це `Corruption` (`CraftedBlockTest.RestartInsideTheLastEntryIsCorruptionOnScan`, `…OnSeek`).
2. **`CompactAll` міг повернутися раніше, ніж відбулася запитана ним компакція,** бо запити ділили один прапорець; тепер кожен запит має номер (ticket).
3. **Після невдалого оновлення `CURRENT` новий MANIFEST видалявся,** хоча `CURRENT` уже міг його називати; тепер він лишається.
4. **Відновлення видаляло щойно записані таблиці, коли `LogAndApply` повертав помилку,** хоча зміна могла вже бути довговічною; наступний `Open` падав з «missing table file». Знайшов `EngineFaultTest.EveryFailedCallDuringRecoveryIsHarmless`.
5. **`RenameFile` у каталог, якого немає, на Windows давав `IOError` замість `NotFound`:** libstdc++ (GCC 15) повертає кожну невдачу `rename` як `EIO`. Знайшла властивість `EnvProperty.MemEnvBehavesLikeTheFileSystem` у CI (MinGW GCC 15; з GCC 16 дефект не відтворюється). Тепер реальна ФС, як і MemEnv, перевіряє каталог цілі (`EnvContractTest.RenameIntoAMissingDirectoryIsNotFound`).

Під час розбору мутантів (9.9) знайдено ще три розбіжності двох реалізацій `Env`; контракт у `lsm/env.h` доповнено:

6. **`MemEnv::RenameFile` поверх каталогу виконувався успішно,** а реальна ФС дає помилку; тепер обидві повертають `IOError` (`EnvContractTest.RenameOntoADirectoryIsIOError`).
7. **`MemEnv::CreateDir` під файлом повертав помилку, але лишав уже створені проміжні каталоги;** тепер він спершу перевіряє весь шлях і нічого не створює (`CreateDirUnderAFileFailsAndCreatesNothing`).
8. **`SyncDir("")` на Windows давав `NotFound`,** а на POSIX синхронізував поточний каталог; тепер `""` — поточний каталог на обох (`EmptyDirectoryNameIsTheCurrentDirectory`).

### 9.9. Розбір мутантів, що вижили (G-02)

Вихідна точка — прогін Mull до розбору (9.5): 216 мутантів, що вижили. Кожного перевірено вручну. Ту саму зміну вносили в копію коду, збирали `lsm_tests` і запускали тести модуля з тим самим фільтром, що й job у CI. Для мутантів `cxx_remove_void_call` додатково дивилися LLVM IR (`clang -O0 -emit-llvm`), щоб з'ясувати, який саме виклик стоїть на позиції зі звіту. Позиції нижче — рядок:стовпець зі звіту Mull, тобто в коді до розбору.

| Висновок | Мутантів |
|---|---|
| вбито новим тестом | 107 |
| артефакт Mull: вилучено деструктор тимчасового об'єкта або мутовано копію деструктора, якої програма не викликає | 40 |
| еквівалентний | 63 |
| відрізняється лише на Windows | 4 |
| мутований вираз прибрано, коли код спрощено | 1 |
| не вбивається без збою пристрою | 1 |
| **Разом** | **216** |

**Вбиті новими тестами (107).**

| Модуль | Тест | Мутанти |
|---|---|---|
| util | `ArenaTest.AllocationsFillTheCurrentBlock` | `arena.cc` 15:13, 26:47, 30:14, 43:13 |
| util | `CodingTest.EncodeFixed64WritesEightBytes` | `coding.h` 22:21 |
| util | `ComparatorTest.ComparesOnlyTheBytesOfTheViews` | `comparator.cc` 13:39, 13:49, 18:31 |
| util | `RandomTest.KnownAnswers`, `UniformAndOneInHaveTheirRates` | `random.h` 11:21, 14:22, 15:22, 16:22, 17:19, 21:41, 24:35, 24:46 |
| env | `EnvContractTest.OutputsAreReplacedNotAppended` | `env.cc` 37:9; `env_std.cc` 248:13; `mem_env.cc` 155:13 |
| env | `EnvContractTest.FailedOpenOrLockLeavesNoObject` | `env_std.cc` 212:15, 224:15, 338:11, 382:15; `mem_env.cc` 119:15, 131:15, 236:11, 264:13 |
| env | `EnvContractTest.DirectoryIsNotReadableAsAFile` | `env_std.cc` 70:11, 105:11 (`<` → `>=`) |
| env | `EnvContractTest.CreateDirUnderAFileFailsAndCreatesNothing` | `env_std.cc` 278:9 |
| env | `EnvContractTest.RenameOntoADirectoryIsIOError` | `env_std.cc` 307:9 |
| env | `EnvContractTest.EmptyDirectoryNameIsTheCurrentDirectory` | `env_std.cc` 323:35 |
| env | `EnvContractTest.FailedLockCanBeRetried` | `env_std.cc` 359:7 |
| env | `EnvContractTest.LockKeepsTheFileContents` | `mem_env.cc` 245:10 |
| env | `EnvContractTest.GetChildrenListsNamesInADirectoryWithALongPath` | `mem_env.cc` 162:16 |
| env | `StdEnvTest.RelativeNamesAreInTheWorkingDirectory` | `env_std.cc` 303:17 |
| env | `StdEnvTest.LockHeldElsewhereFailsUntilReleased` | `env_std.cc` 363:7, 364:7 |
| env | `StdEnvTest.RefusedRemoveIsIOError` | `env_std.cc` 270:14 |
| memtable | `MemTableIteratorTest.EachSeekUsesOnlyItsOwnTarget` | `memtable.cc` 23:8 |
| memtable | `MemTableTest.ValueAtLimitIsAccepted` | `memtable.cc` 54:48 |
| memtable | новий `assert` у `MemTable::Add`: запис заповнює рівно виділений буфер | `memtable.cc` 65:46 |
| memtable | `MemTableTest.FlushIsDueExactlyAtTheWriteBufferSize` | `memtable.h` 60:37 |
| memtable | `SkipListTest.HeightIsCappedAtTheMaximum` | `skiplist.h` 29:17 |
| memtable | `SkipListTest.NodesHoldOnlyTheirOwnLinks` | `skiplist.h` 156:78 |
| wal | `WalTest.ZerosLongerThanAReadChunkFollowedByDataAreCorruption` | `log_reader.cc` 82:15, 82:22 |
| filter | `BloomFilterTest.SmallestBitArrayAndLargestProbeCountAreUsed` | `bloom_filter.cc` 63:11, 69:19 |
| sstable | `BlockCreateTest.FailureLeavesNoBlock` | `block.cc` 11:10 |
| sstable | `CraftedBlockTest.CutEntryHeaderIsCorruption` | `block.cc` 49:13 |
| sstable | `CraftedBlockTest.MalformedRestartKeyIsCorruptionOnSeek` | `block.cc` 131:9 |
| sstable | `BlockBuilderTest.SizeEstimateIsTheFinishedSize` | `block_builder.cc` 26:25, 26:37, 26:44, 26:63 |
| sstable | `BlockBuilderTest.LongCommonPrefixIsSharedInFull` | `block_builder.cc` 38:47, 38:59 |
| sstable | `BlockReadTest.ContentsAreEmptyAfterEveryError` | `format.cc` 83:13, 94:15, 98:15, 110:17 |
| sstable | `BlockReadTest.ViewOfTheFilesMemoryIsCopied` | `format.cc` 101:21, 104:44 |
| sstable | `TableTest.FailedOpenLeavesNoTable` | `table.cc` 21:10 |
| sstable | `TableTest.IndexBlockRunningIntoTheFooterIsOutOfRange` | `table.cc` 52:41 |
| sstable | `TableTest.DamagedDataBlockIsCorruptionOnSeek` | `table.cc` 229:5 |
| sstable | `TableTest.ScanYieldsEveryEntryOnceInOrder` | `table.cc` 256:18 |
| sstable | `TableTest.SeeksWithinTheCurrentBlockReadItOnce` | `table.cc` 260:9, 260:30, 264:53 |
| sstable | `TableTest.DamagedIndexEntryIsCorruptionOnScan` | `table.cc` 274:13 |
| sstable | `TableBlockCacheTest.BlocksAreChargedTheirSize` | `table_block_cache.h` 41:34 |
| sstable | `TableTest.EntryAtTheSizeLimitsIsAccepted`, `OversizedValueIsRejected` | `table_builder.cc` 33:18, 33:52, 33:59 |
| sstable | `TableTest.PointLookupsOfLongKeysFindEveryKey` | `table_builder.cc` 50:36 |
| sstable | `TableTest.BlockIsCutWhenItReachesBlockSize` | `table_builder.cc` 53:41 |
| compaction | `CompactionIteratorTest.SeekSkipsDroppedEntries` | `compaction.cc` 59:18, 64:5 |
| compaction | `CompactionTest.ZeroTargetSizeGivesOneEntryPerOutput` | `compaction.cc` 159:32 |
| db | `FileNameTest.LargestNumberIsParsed` | `filename.cc` 31:11 |
| db | `VersionEditTest.NewFileKeysOfTheTagSizeAreAccepted` | `version_edit.cc` 123:53, 123:60 |
| db | `VersionTest.FailedOpenLeavesNoTableFile` | `version_set.cc` 20:8 |
| db | `VersionTest.CheckInvariantsFindsAnInvertedKeyRange` | `version_set.cc` 115:29 |
| db | `VersionTest.Level1FilesSharingAUserKeyOverlap` | `version_set.cc` 129:57 |
| db | `VersionSetTest.RecoveryContinuesAtTheNextFileNumber` | `version_set.cc` 292:50 |
| db | `VersionSetTest.NumbersOfAppliedFilesAreNotReused` | `version_set.cc` 389:5 |
| db | `VersionSetTest.EditsOfOneSessionShareAManifest` | `version_set.cc` 396:8 |
| db | `EngineTest.OptionsOutOfRangeAreInvalidArgument` (межа `cache_shard_bits = 0`) | `db_impl.cc` 62:26 |
| db | `EngineTest.FailedOpenLeavesNoEngine` | `db_impl.cc` 70:7 |
| db | `EngineTest.BlockCacheServesRepeatedReads` | `db_impl.cc` 89:50 (`>` → `<=`) |
| db | `EngineTest.FailedManifestUpdateAtOpenRemovesTheNewWal` | `db_impl.cc` 197:10 |
| db | `EngineTest.ReplayPastTheLastSequenceNumberIsCorruption` | `db_impl.cc` 223:14 |
| db | `EngineTest.ValueOfTheMaximumSizeIsAccepted` | `db_impl.cc` 323:20 |
| db | `EngineTest.CallsAfterCloseAreInvalidArgumentAfterAnErrorToo` | `db_impl.cc` 327:15, 669:15 |
| db | `EngineTest.SequenceNumbersEndAtTheMaximum` | `db_impl.cc` 335:11 |
| db | `EngineTest.FlushWithNothingToFlushDoesNothing` | `db_impl.cc` 367:24 |
| db | `EngineTest.WritesWaitWhileLevel0IsAtTheStopTrigger` | `db_impl.cc` 374:61, 376:14 (тайм-аут) |
| db | `EngineTest.ReadsSeeEveryEarlierWrite` | `db_impl.cc` 477:25, 520:25 |
| db | `EngineTest.CompactionStartsWhenLevel0ReachesTheTrigger` | `db_impl.cc` 550:62 |
| db | `EngineTest.CheckInvariantsFindsATableOfTheWrongSize` | `db_impl.cc` 719:29 |
| db | `EngineTest.CloseReportsAFailedWalSync` | `db_impl.cc` 751:7 |

Два тести з таблиці (`RandomTest.*` і `StdEnvTest.*`) раніше не входили до наборів своїх модулів у Mull; тепер входять (`.github/workflows/ci.yml`).

**Артефакти Mull (40).** Mull показує текст усього оператора, але в IR на 38 із цих позицій єдиний виклик без результату — деструктор тимчасового об'єкта: `Status`, `std::string`, `std::filesystem::path`, `LookupKey`, `FileMetaData` або `unique_ptr`/`shared_ptr` після `std::move`. Без такого деструктора програма робить те саме; щонайбільше витікає пам'ять, а її бачить лише LeakSanitizer, з яким Mull тести не запускає. Самі виклики цих операторів (`RemoveFile`, `push_back`, `Insert`) або повертають значення, тож цей мутатор їх не чіпає, або вбиті. Позиції:

- `arena.cc` 58:3;
- `env.cc` 31:5; `env_std.cc` 255:7, 306:5;
- `lru_cache.cc` 150:5, 166:3;
- `block.cc` 38:3; `table.cc` 74:3, 141:3, 270:9, 275:11; `table_block_cache.h` 42:5;
- `compaction.cc` 135:5, 138:5, 191:7;
- `builder.cc` 38:5, 47:5, 48:5;
- `db_impl.cc` 97:21, 160:7, 198:5, 200:5, 256:5, 301:7, 393:7, 395:7, 502:3, 504:5, 508:7, 588:7, 642:7;
- `db_iter.cc` 51:5;
- `version_set.cc` 43:3, 50:5, 162:5, 191:5, 358:7, 367:5.

Ще два мутанти вилучають єдиний виклик у тілі деструктора: `mem_env.cc` 296:37 (`Unlock` у деструкторі `MemFileLock`) і `lru_cache.cc` 34:14 (`Clear()` у деструкторі шарду кешу). Таку саму зміну, внесену вручну, вбивають відповідно наявний `EnvContractTest.ReleasedLockCanBeTakenAgain` і новий `LRUCacheTest.DestroyedCacheReleasesItsValues`, а в Mull обидва мутанти виживають; імовірно, Mull мутував іншу з копій деструктора, які генерує компілятор. Так само вручну вбито `fs::rename` на позиції `env_std.cc` 306:5.

**Еквівалентні (63).**

- *Межа, на якій обидві гілки дають те саме (21).*
  - `crc32.cc` 37:12: останні 4 байти обробляє побайтовий цикл, CRC той самий.
  - `log_reader.cc` 31:22: зайве читання нульової довжини одразу завершує цикл.
  - `mem_env.cc` 24:14, 29:11: копіюється 0 байтів.
  - `mem_env.cc` 162:23: різниця лише для імені, що закінчується на `/`, а таких імен немає.
  - `env_std.cc` 70:11, 105:11 (`<` → `<=`): після повного читання помилки не буває.
  - `memtable.cc` 68:12, 75:14: `memcpy` нуля байтів.
  - `skiplist.h` 251:14: висота дорівнює поточній, цикл порожній.
  - `block.cc` 134:49: ключі унікальні, знаходиться той самий запис.
  - `block.cc` 215:26: рівність обробляється раніше.
  - `compaction.cc` 24:57, 27:55: при рівних ключах присвоюється те саме.
  - `merging_iterator.cc` 56:36: дочірній ітератор ніколи не порівнюється сам із собою.
  - `db_iter.cc` 48:51: `target == lower`, присвоюється те саме значення.
  - `version_set.cc` 281:77, 330:77: сортуються файли L1, а їхні найменші ключі різні.
  - `db_impl.cc` 609:46: `force` важить, лише коли в L0 менше `level0_compaction_trigger` файлів, а без ручного запиту компакція тоді не запускається.
  - `builder.cc` 87:13: перевіряються лише таблиці, у яких щонайменше один запис.
  - `db_impl.cc` 89:50 (`>` → `>=`): кеш ємністю 0 нічого не зберігає, як і відсутній кеш.
- *Зайве скидання або присвоєння (17).*
  - `block.cc` 159:10, 172:10, 194:7: повторне скидання стану ітератора.
  - `table.cc` 251:16, 277:20: скидання `data_iter_` ззовні не видно.
  - `table.cc` 274:36: `Fail(OK)` нічого не робить.
  - `skiplist.h` 175:21 (два мутанти): ланки голови вже обнулив `NewNode`.
  - `compaction.cc` 105:27: OK присвоюється замість OK.
  - `compaction.cc` 164:14: помилку однаково перехоплює перевірка після циклу.
  - `bloom_filter.cc` 107:9: `keys_` не очищено, але зсуви ключів лишаються правильними.
  - `db_iter.cc` 90:30: статусу, що вже OK, присвоюється OK.
  - `db_impl.cc` 570:10: зайвий `notify_all`, бо `Close` будить усіх після `shutting_down_`.
  - `env_std.cc` 109:5: наступне читання починається з `fseek`, який однаково скидає EOF.
  - `env_std.cc` 133:14: запис 0 байтів.
  - `env_std.cc` 194:5: `close` однаково знімає `flock`.
  - `env_std.cc` 263:9: `exists(st)` покриває помилку `status`.
- *Змінюється лише ємність буфера або момент звільнення (11).*
  - `dbformat.cc` 15:27, `bloom_filter.cc` 100:24: `reserve`.
  - `db_impl.cc` 177:7: MemTable звільняється кількома рядками пізніше.
  - `db_impl.cc` 199:15, 394:12, 758:15: об'єкт уже закритого файлу звільняється пізніше.
  - `db_impl.cc` 404:10, 753:10, `version_set.cc` 365:12: `wal::Writer` звільняється пізніше; його деструктор нічого не робить із файлом.
  - `version_set.cc` 411:20: старий MANIFEST закриває наступний `StartNewManifest`.
  - `db_impl.cc` 160:61: `IgnoreError()` — порожня функція.
- *Той самий код статусу, інший текст повідомлення (5).*
  - `block.cc` 13:23, `table.cc` 22:17.
  - `table.cc` 110:42: дані за межею перехоплює CRC блоку.
  - `format.cc` 72:23, 76:24: помилку перехоплює перевірка трейлера.
- *Вхід, недосяжний на практиці (9).*
  - `block.cc` 14:16, 14:23: блок ≥ 4 ГіБ.
  - `skiplist.h` 185:34, 206:34, 225:34: висота ≥ 15, тобто порядку 4¹⁴ записів.
  - `skiplist.h` 252:40: лише висота 16.
  - `skiplist.h` 160:21: `nullptr` пишеться за останню ланку вузла, у ще не видану частину арени, яку потім перезаписують. ASan побачив би це лише для вузла в самому кінці блоку арени.
  - `env_std.cc` 324:12, 357:12: дескриптор 0 зайнятий stdin, тож `open` його не повертає.

**Лише на Windows (4).** Ці мутанти прибирають закриття файлу перед `RemoveFile`: `env.cc` 29:8, `builder.cc` 33:8, `version_set.cc` 49:12, 366:10. Відкритий файл не можна видалити лише на Windows. На Linux, де працює Mull, і в MemEnv поведінка та сама.

**Прибрано спрощенням (1).** `version_set.cc` 207:15. Умову `current.empty() || current.back() != '\n'` замінено на `!current.ends_with('\n')`. Мутант, що вимикав перевірку на порожній рядок, «виживав» лише тому, що `back()` порожнього рядка (невизначена поведінка) повертав нульовий байт. Мутанти нового виразу вбивають тести `VersionSetTest` (перевірено вручну).

**Не вбивається без збою пристрою (1).** `env_std.cc` 106:7: вилучено `clearerr` після помилки читання у `StdRandomAccessFile`. Тоді прапорець помилки лишається, і наступне коротке читання з того самого файлу (кінець файлу) хибно дає `IOError`. Мутант не еквівалентний, але для перевірки потрібна тимчасова помилка читання, після якої той самий файл знову читається. Реальна ФС такої помилки на вимогу не дає: каталог, відкритий як файл, не читається жодного разу. Такий самий мутант у `StdSequentialFile` (`env_std.cc` 71:7) з'явився в повторному прогоні (нижче).

**Повторний прогін.** Mull на коді з новими тестами лишив 111 мутантів, що вижили: 108 — ті, що лишилися з розібраних вище (40 артефактів, 63 еквівалентні, 4 лише для Windows, 1 без збою пристрою; у кількох файлах рядки зсунулися на 1–4), і ще 3, які в першому прогоні завершилися тайм-аутом і тому лічилися вбитими:

- `mem_env.cc` 24:27: `offset >= 42` замість `offset >= file.data.size()`. Жоден тест не читав файл MemEnv далі 42-го байта. Вбиває новий `EnvContractTest.LongFileReadsBackFromEveryOffset`: файл на 1 000 байтів читається послідовно шматками і з довільних зміщень.
- `db_impl.cc` 239:12: вилучено `mem->reset()` після flush під час відновлення. Тоді та сама MemTable отримує наступні записи, і кожен наступний запис знову скидає її всю, тож ті самі записи потрапляють у тисячі таблиць. Вміст бази лишався правильним, а тест перевіряв лише його. Тепер `EngineTest.RecoveryFlushesALargeLogIntoSeveralTables` вимагає, щоб компакція всіх таблиць після відновлення не відкинула жодного запису, тобто щоб кожен запис потрапив рівно в одну таблицю.
- `env_std.cc` 71:7: вилучено `clearerr` після помилки читання у `StdSequentialFile`; не вбивається з тієї самої причини, що й 106:7.

Обидва нові тести вбивають свої мутанти в копії коду. В останньому прогоні Mull (9.5) `mem_env.cc` 24:27 вбито, а `db_impl.cc` 239:12 завершився тайм-аутом: з цим мутантом відновлення в тесті стає квадратичним за кількістю записів, і інструментована збірка не вкладається у 120 с (у копії коду тест падає на новій перевірці через 75 с). Лишається 109 мутантів, що вижили, і кожен описано в цьому розділі. Не еквівалентні з них лише два мутанти `clearerr` (`env_std.cc` 71:7 і 106:7) — це єдиний виняток у вимозі G-02.
