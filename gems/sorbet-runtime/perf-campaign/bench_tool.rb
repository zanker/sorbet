# frozen_string_literal: true
# Benchmark runner/comparator for sorbet-runtime perf work.
#
#   ruby bench_tool.rb run <task> [runs=5] [out=FILE.json]
#     Runs `bundle exec rake bench:<task>` <runs> times from the sorbet-runtime
#     dir, parses every metric line, writes JSON {task, runs, metrics: {label =>
#     {unit, values, median}}} to out (default: bench_<task>.json in cwd).
#
#   ruby bench_tool.rb compare <before.json> <after.json>
#     Prints per-label before/after/delta%. Negative delta = improvement.
#     Exit code is always 0; interpretation is the caller's job.

require 'json'
require 'open3'

Encoding.default_external = Encoding::UTF_8
Encoding.default_internal = Encoding::UTF_8

RUNTIME_DIR = ENV['BENCH_RUNTIME_DIR'] || '/usr/src/sorbet/gems/sorbet-runtime'

UNIT_TO_NS = {'ns' => 1.0, "μs" => 1000.0, 'us' => 1000.0, 'ms' => 1_000_000.0}.freeze

def parse_output(text)
  metrics = {} # label => {unit:, value:}
  add = lambda do |label, unit, value|
    key = label
    n = 2
    while metrics.key?(key)
      key = "#{label} ##{n}"
      n += 1
    end
    metrics[key] = {unit: unit, value: value}
  end

  pending_label = nil
  text.each_line do |line|
    line = line.chomp
    # Benchmark.measure output following a "label:" line: take real time (parens)
    if pending_label && (m = line.match(/^\s+[\d.]+\s+[\d.]+\s+[\d.]+\s*\(\s*([\d.]+)\)\s*$/))
      add.call(pending_label, 's', m[1].to_f)
      pending_label = nil
      next
    end
    pending_label = nil

    case line
    when /^(Allocations.*?):\s+(\d+)$/
      add.call(Regexp.last_match(1), 'allocs', Regexp.last_match(2).to_i)
    when /^(.+?):\s+([\d.]+)\s+(ns|μs|us|ms)\s+(\d+)$/ # e.g. "run_all_sigs: 973 μs 2772"
      label = Regexp.last_match(1)
      add.call(label, 'ns', Regexp.last_match(2).to_f * UNIT_TO_NS.fetch(Regexp.last_match(3)))
      add.call("#{label} allocs", 'allocs', Regexp.last_match(4).to_i)
    when /^(.+?):\s+([\d.]+)\s+(ns|μs|us|ms)(?:\/\w+)?,\s+([\d.]+)\s+allocs(?:\/\w+)?$/
      label = Regexp.last_match(1)
      add.call(label, 'ns', Regexp.last_match(2).to_f * UNIT_TO_NS.fetch(Regexp.last_match(3)))
      add.call("#{label} allocs", 'allocs', Regexp.last_match(4).to_f)
    when /^(.+?):\s+([\d.]+)\s+(ns|μs|us|ms)$/
      add.call(Regexp.last_match(1), 'ns', Regexp.last_match(2).to_f * UNIT_TO_NS.fetch(Regexp.last_match(3)))
    when /^(.+):$/ # label line; next line may be Benchmark.measure numbers
      pending_label = Regexp.last_match(1)
    end
  end
  metrics
end

def median(arr)
  s = arr.sort
  n = s.length
  n.odd? ? s[n / 2] : (s[n / 2 - 1] + s[n / 2]) / 2.0
end

# Time metrics use min (least noise-contaminated run, standard for
# microbenchmarks); allocation counts use median (deterministic).
def summary(unit, values)
  unit == 'allocs' ? median(values) : values.min
end

case ARGV[0]
when 'run'
  task = ARGV[1] or abort 'usage: bench_tool.rb run <task> [runs] [out.json]'
  runs = (ARGV[2] || 5).to_i
  out = ARGV[3] || "bench_#{task}.json"
  all = [] # array of {label => {unit:, value:}}
  runs.times do |i|
    stdout, stderr, status = Open3.capture3('bundle', 'exec', 'rake', "bench:#{task}", chdir: RUNTIME_DIR)
    unless status.success?
      warn "run #{i + 1} FAILED:\n#{stdout}\n#{stderr}"
      exit 1
    end
    parsed = parse_output(stdout)
    warn "run #{i + 1}/#{runs}: #{parsed.size} metrics"
    all << parsed
  end
  labels = all.flat_map(&:keys).uniq
  metrics = {}
  labels.each do |label|
    entries = all.map { |run| run[label] }.compact
    values = entries.map { |e| e[:value] }
    metrics[label] = {'unit' => entries.first[:unit], 'values' => values, 'median' => summary(entries.first[:unit], values)}
  end
  File.write(out, JSON.pretty_generate({'task' => task, 'runs' => runs, 'metrics' => metrics}))
  puts "wrote #{out}"
  metrics.each { |l, m| puts format('%-70s %12.3f %s', l, m['median'], m['unit']) }
when 'compare'
  before = JSON.parse(File.read(ARGV[1]))
  after = JSON.parse(File.read(ARGV[2]))
  puts format('%-70s %14s %14s %9s', 'metric', 'before', 'after', 'delta')
  (before['metrics'].keys | after['metrics'].keys).each do |label|
    b = before['metrics'][label]
    a = after['metrics'][label]
    if b.nil? || a.nil?
      puts format('%-70s %14s %14s %9s', label, b ? b['median'].round(3) : 'MISSING', a ? a['median'].round(3) : 'MISSING', '-')
      next
    end
    delta = b['median'].zero? ? 0.0 : (a['median'] - b['median']) / b['median'] * 100
    flag = delta <= -4 ? ' IMPROVED' : (delta >= 4 ? ' REGRESSED' : '')
    puts format('%-70s %14.3f %14.3f %+8.2f%%%s', label, b['median'], a['median'], delta, flag)
  end
else
  abort 'usage: bench_tool.rb run|compare ...'
end
