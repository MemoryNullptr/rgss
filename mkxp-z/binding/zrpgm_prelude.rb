# zrpgm_prelude.rb
#
# Ruby half of the Windows layer (the native half is zrpgm-win32.cpp).
# Evaluated once, after the engine's classes exist and before any script of
# the game. It makes three things behave the way a script written for RGSS
# on Windows expects:
#
#   1. paths: backslashes, drive letters and letter case, in everything
#      Ruby offers to reach the disk;
#   2. Win32API: the functions that only make sense in Ruby (the ones the
#      RGSS DLL itself exports);
#   3. the environment variables Windows always has.
#
# This file is part of mkxp and is distributed under the same license
# (GNU General Public License, version 2 or later).

module ZRPGM
  RUNTIME_VERSION = 1

  # Path as a Windows script wrote it -> the file on disk. Anything that is
  # not a String (a file descriptor, nil) passes through.
  def self.path(p)
    return p unless p.is_a?(String)
    return p if p.empty? || p.include?("\0")
    q = native_path(p)
    q.force_encoding(p.encoding) if q.respond_to?(:force_encoding) && p.encoding != Encoding::BINARY
    q
  rescue Exception
    p
  end

  # Same, without looking at the disk: for functions that only take a path
  # apart (dirname, basename) and for patterns.
  def self.slashes(p)
    return p unless p.is_a?(String)
    return p unless p.include?("\\") || p =~ /\A[A-Za-z]:/
    q = p.tr("\\", "/")
    q = q.sub(/\A[A-Za-z]:(?=\/|\z)/, "")
    q.empty? ? "/" : q
  end

  # Pattern for Dir.glob: the part before the first wildcard is a real
  # directory and is found ignoring case.
  def self.pattern(p)
    return p unless p.is_a?(String)
    q = slashes(p)
    parts = q.split("/", -1)
    fixed = []
    fixed << parts.shift while !parts.empty? && parts.first !~ /[*?\[{]/
    return path(q) if parts.empty?
    return q if fixed.empty? || fixed == [""]
    (fixed.length == 1 && fixed[0] == "." ? ["."] : [path(fixed.join("/"))]).concat(parts).join("/")
  rescue Exception
    p
  end

  # A path whose content is about to be read. A game packed for Android
  # keeps its big files inside archives the engine reads in place; when a
  # script opens one of those with Ruby's own File, it is copied out to the
  # game folder first.
  def self.file(p)
    return p unless p.is_a?(String)
    return p if p.empty? || p.include?("\0")
    q = file_path(p)
    q.force_encoding(p.encoding) if q.respond_to?(:force_encoding) && p.encoding != Encoding::BINARY
    q
  rescue Exception
    p
  end

  # Wraps singleton methods of 'target' so their path arguments go through
  # 'via' first. 'which' says where the paths are: :first, :all, :two, or
  # :rest (every argument after the first). With 'probe' (:file or
  # :directory) the method is a yes/no question about a path, and the
  # answer is also yes when the game's archives have it.
  def self.wrap(target, names, which, via = :path, probe = nil)
    patch = Module.new
    names.each do |name|
      next unless target.respond_to?(name, true)
      conversion =
        case which
        when :first then "args[0] = ZRPGM.#{via}(args[0]) unless args.empty?"
        when :all   then "args.map! { |a| ZRPGM.#{via}(a) }"
        when :two   then "args[0] = ZRPGM.#{via}(args[0]) unless args.empty?; args[1] = ZRPGM.#{via}(args[1]) if args.length > 1"
        when :rest  then "(1...args.length).each { |i| args[i] = ZRPGM.#{via}(args[i]) }"
        end
      answer = probe ? " || ZRPGM.archive_kind(asked) == :#{probe}" : ""
      patch.module_eval <<-RUBY, __FILE__, __LINE__ + 1
        def #{name}(*args, **options, &block)
          asked = args[0]
          #{conversion}
          super(*args, **options, &block)#{answer}
        end
      RUBY
    end
    target.singleton_class.prepend(patch)
  end

  wrap(IO, %w(open new sysopen read binread readlines foreach), :first, :file)
  wrap(IO, %w(write binwrite), :first)

  wrap(File, %w(exist? exists? file? readable?), :first, :path, :file)
  wrap(File, %w(directory?), :first, :path, :directory)
  wrap(File, %w(size size? zero? empty? mtime ctime atime stat lstat ftype), :first, :file)
  wrap(File, %w(writable? executable? truncate symlink? readlink realpath), :first)
  wrap(File, %w(delete unlink), :all)
  wrap(File, %w(rename link symlink expand_path absolute_path), :two)
  wrap(File, %w(chmod), :rest)
  wrap(File, %w(dirname basename extname split), :first, :slashes)

  wrap(FileTest, %w(exist? exists? file? readable?), :first, :path, :file)
  wrap(FileTest, %w(directory?), :first, :path, :directory)
  wrap(FileTest, %w(size size? zero?), :first, :file)
  wrap(FileTest, %w(writable? executable?), :first)

  wrap(Dir, %w(exist? exists?), :first, :path, :directory)
  wrap(Dir, %w(mkdir rmdir delete unlink entries children each_child foreach empty? chdir open new), :first)
  wrap(Dir, %w(glob []), :first, :pattern)

  # Listing a directory also shows what the archives have in it.
  module ArchiveDirs
    def entries(*args, **options)
      real =
        begin
          super
        rescue SystemCallError
          raise unless ZRPGM.archive_kind(args[0]) == :directory
          [".", ".."]
        end
      real | ZRPGM.archive_entries(args[0])
    end

    def children(*args, **options)
      entries(*args, **options) - [".", ".."]
    end
  end
  Dir.singleton_class.prepend(ArchiveDirs)

  # What scripts call without a receiver.
  module KernelPaths
    def open(*args, **options, &block)
      args[0] = ZRPGM.path(args[0]) unless args.empty?
      super(*args, **options, &block)
    end

    def save_data(object, filename)
      super(object, ZRPGM.path(filename))
    end
  end
  Object.prepend(KernelPaths)

  # ------------------------------------------------------------------
  # Functions of the RGSS DLL (RGSS104E.dll, RGSS202J.dll, RGSS301.dll...)
  # that scripts call through Win32API. They are about the Ruby
  # interpreter itself, so this is where they can be answered.
  # ------------------------------------------------------------------
  module RubyFunctions
    def self.text(value)
      s = value.to_s
      zero = s.index("\0")
      s = s[0, zero] if zero
      s.dup.force_encoding("UTF-8")
    end

    RGSS = {
      "RGSSEval" => lambda do |code|
        begin
          eval(text(code), TOPLEVEL_BINDING)
          0
        rescue Exception => e
          ZRPGM.log("[win32] RGSSEval: #{e.class}: #{e.message}")
          6
        end
      end,
      "RGSSGetInt" => lambda do |code|
        begin
          eval(text(code), TOPLEVEL_BINDING).to_i
        rescue Exception
          0
        end
      end,
      "RGSSGetBool" => lambda do |code|
        begin
          eval(text(code), TOPLEVEL_BINDING) ? 1 : 0
        rescue Exception
          0
        end
      end,
    }

    def self.find(dll, func)
      name = dll.tr("\\", "/")
      name = name[(name.rindex("/") + 1)..-1] if name.include?("/")
      name = name.downcase.sub(/\.dll\z/, "")
      return nil unless name =~ /\Argss\d{3}[ej]?\z/
      RGSS[func]
    end
  end
end

class Win32API
  alias_method :zrpgm_native_initialize, :initialize
  alias_method :zrpgm_native_call, :call

  def initialize(dll, func, import = nil, export = nil)
    dll = dll.to_s
    func = func.to_s
    @zrpgm_ruby = ZRPGM::RubyFunctions.find(dll, func)
    return if @zrpgm_ruby
    zrpgm_native_initialize(dll, func, import, export.nil? ? nil : export.to_s)
  end

  def call(*args)
    return @zrpgm_ruby.call(*args) if @zrpgm_ruby
    zrpgm_native_call(*args)
  end

  alias_method :Call, :call
end

# Environment variables every Windows session has. Scripts build save
# paths from them without checking for nil.
begin
  data = ZRPGM.windows_path(ZRPGM.user_data_dir)
  {
    "APPDATA" => data, "LOCALAPPDATA" => data, "USERPROFILE" => data,
    "HOMEDRIVE" => "Z:", "HOMEPATH" => data.sub(/\A[A-Za-z]:/, ""),
    "TEMP" => data, "TMP" => data,
    "USERNAME" => "Player", "COMPUTERNAME" => "ANDROID", "OS" => "Windows_NT",
    "SystemDrive" => "Z:", "SystemRoot" => "Z:\\Windows", "windir" => "Z:\\Windows",
    "ProgramFiles" => "Z:\\Program Files",
  }.each { |name, value| ENV[name] = value if ENV[name].nil? }
rescue Exception => e
  ZRPGM.log("[zrpgm] environment: #{e.class}: #{e.message}")
end

# Diagnostics. With a file named zrpgm_trace.txt in the game folder, every
# exception the scripts raise goes to the log, including the ones the game
# rescues by itself (a game's own error screen often hides the real cause).
if File.exist?("zrpgm_trace.txt")
  begin
    ZRPGM.const_set(:TRACE, TracePoint.new(:raise) do |tp|
      e = tp.raised_exception
      next if e.is_a?(SystemExit)
      line = "[trace] ".b
      line << e.class.to_s.b << ": " << e.message.to_s.b[0, 400]
      line << " @ " << tp.path.to_s.b << ":" << tp.lineno.to_s
      (e.backtrace || [])[1, 4].to_a.each { |frame| line << " < " << frame.to_s.b }
      ZRPGM.log(line)
    end)
    ZRPGM::TRACE.enable
    # On Android, a call into Java that failed: the method of the engine it
    # happened in, whether a fiber was running, and where the script called
    # it from. Every method written in C passes here, so this is slow.
    root = (Fiber.current rescue nil)
    ZRPGM.const_set(:JAVA_TRACE, TracePoint.new(:c_return) do |tp|
      next unless ZRPGM.java_failed?
      fiber = (Fiber.current rescue nil)
      line = "[trace] a call into Java failed in ".b
      line << tp.defined_class.to_s.b << "#" << tp.method_id.to_s.b
      line << " (inside a fiber)" unless fiber.equal?(root)
      line << " @ " << tp.path.to_s.b << ":" << tp.lineno.to_s
      ((caller(2, 3) rescue nil) || []).each { |frame| line << " < " << frame.to_s.b }
      ZRPGM.log(line)
    end)
    ZRPGM::JAVA_TRACE.enable
    ZRPGM.log("[zrpgm] exception trace is on (zrpgm_trace.txt)")
  rescue Exception => e
    ZRPGM.log("[zrpgm] trace: #{e.class}")
  end
end

# Names that the Ruby of the RPG Maker era had and today's does not.
# (After ruby_classic_wrap.rb by WaywardHeart, CC0.)
class Hash
  alias_method :index, :key unless method_defined?(:index)
end

class Object
  TRUE = true unless const_defined?(:TRUE)
  FALSE = false unless const_defined?(:FALSE)
  NIL = nil unless const_defined?(:NIL)

  alias_method :id, :object_id unless method_defined?(:id)
  alias_method :type, :class unless method_defined?(:type)
end

class NilClass
  def id
    4
  end
end

class TrueClass
  def id
    2
  end
end

if defined?(BasicObject) && BasicObject.instance_method(:initialize).arity == 0
  class BasicObject
    def initialize(*args)
    end
  end
end
